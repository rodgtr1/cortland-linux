// cortland-mcp: a Model Context Protocol server exposing Cortland's pane
// orchestration as MCP tools, over stdio (newline-delimited JSON-RPC 2.0).
// Each tools/call becomes the same control-socket request cortland-ctl sends.
//
// Register it with an MCP client, e.g. in .mcp.json:
//   { "mcpServers": { "cortland": { "command": "/usr/bin/cortland-mcp" } } }

#include "ipcclient.h"
#include "mcpcatalog.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

std::mutex g_stdout;

// One message per line; a lock keeps replies from concurrent tool calls from
// interleaving on the protocol channel.
void sendMessage(const QJsonObject& message) {
    const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    std::lock_guard<std::mutex> lock(g_stdout);
    fwrite(line.constData(), 1, size_t(line.size()), stdout);
    fflush(stdout);
}

void respond(const QJsonValue& id, const QJsonObject& result) {
    sendMessage({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
}

void respondError(const QJsonValue& id, int code, const QString& message) {
    sendMessage({{"jsonrpc", "2.0"}, {"id", id}, {"error", QJsonObject{{"code", code}, {"message", message}}}});
}

QJsonObject toolResult(const QString& text, bool isError = false) {
    return {{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}, {"isError", isError}};
}

const QList<mcp::Tool>& catalog() {
    static const QList<mcp::Tool> tools = mcp::tools();
    return tools;
}

void callTool(const QJsonValue& id, const QJsonObject& params) {
    const QString name = params.value("name").toString();
    const mcp::Tool* tool = nullptr;
    for (const mcp::Tool& t : catalog())
        if (t.name == name) tool = &t;
    if (!tool) return respondError(id, -32602, "Unknown tool: " + (name.isEmpty() ? QStringLiteral("<none>") : name));
    const QJsonObject args = params.value("arguments").toObject();

    try {
        if (tool->execute) return respond(id, toolResult(tool->execute(args)));
        const QJsonObject request = tool->buildRequest(args);
        const auto reply = ipc::send(request);
        if (!reply) return respond(id, toolResult("Cortland is not responding. Is the app running?", true));
        if (!reply->value("ok").toBool()) {
            const QString error = reply->value("error").toString();
            return respond(id, toolResult(error.isEmpty() ? QStringLiteral("Cortland rejected the request.") : error, true));
        }
        respond(id, toolResult(tool->render(reply->value("result").toObject())));
    } catch (const mcp::ToolError& e) {
        respond(id, toolResult(e.message, true));
    }
}

// Tool calls run on their own threads (a wait can block for an hour), and
// every one is tracked so none is left running into static destruction,
// where it would reply through freed state. The list is the read loop's
// alone; finished threads are joined as it goes.
struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
};
std::list<Worker> g_workers;
std::mutex g_doneMutex;
std::condition_variable g_doneChanged;

void joinFinished() {
    for (auto it = g_workers.begin(); it != g_workers.end();) {
        if (it->done->load()) {
            it->thread.join();
            it = g_workers.erase(it);
        } else {
            ++it;
        }
    }
}

void startCall(const QJsonValue& id, const QJsonObject& params) {
    joinFinished();
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread thread([id, params, done] {
        callTool(id, params);
        {
            std::lock_guard<std::mutex> lock(g_doneMutex);
            done->store(true);
        }
        g_doneChanged.notify_all();
    });
    g_workers.push_back({std::move(thread), done});
}

// At end of input: calls about to finish get a moment to reply, then all are
// joined. One still blocked (a long wait) has no client left to reply to and
// can't be interrupted, so the process ends without running static
// destructors under it.
int finish() {
    constexpr auto kGrace = std::chrono::seconds(2);
    bool allDone;
    {
        std::unique_lock<std::mutex> lock(g_doneMutex);
        allDone = g_doneChanged.wait_for(lock, kGrace, [] {
            for (const Worker& w : g_workers)
                if (!w.done->load()) return false;
            return true;
        });
    }
    if (!allDone) {
        std::lock_guard<std::mutex> lock(g_stdout);
        fflush(stdout);
        std::_Exit(0);
    }
    for (Worker& w : g_workers) w.thread.join();
    g_workers.clear();
    return 0;
}

} // namespace

int main() {
    // A client that disconnects, or a socket that closes mid-write, must not
    // kill this long-lived server with SIGPIPE.
    std::signal(SIGPIPE, SIG_IGN);
    fprintf(stderr, "cortland-mcp: ready on %s\n", qPrintable(ipc::socketPath()));

    const QStringList supported = {"2025-06-18", "2025-03-26", "2024-11-05"};
    std::string raw;
    while (std::getline(std::cin, raw)) {
        const QByteArray line = QByteArray::fromStdString(raw).trimmed();
        if (line.isEmpty()) continue;
        const QJsonObject message = QJsonDocument::fromJson(line).object();
        if (message.isEmpty()) continue;
        const QString method = message.value("method").toString();
        const bool hasId = message.contains("id");  // notifications have none
        const QJsonValue id = message.value("id");
        const QJsonObject params = message.value("params").toObject();

        if (method == "initialize") {
            if (!hasId) continue;
            const QString requested = params.value("protocolVersion").toString();
            respond(id, {{"protocolVersion", supported.contains(requested) ? requested : supported.first()},
                         {"capabilities", QJsonObject{{"tools", QJsonObject{}}}},
                         {"serverInfo", QJsonObject{{"name", "cortland"}, {"version", "1.0.0"}}},
                         {"instructions", "Control Cortland terminal panes and orchestrate visible worker agents. Call "
                                          "cortland_pane_list first to discover pane IDs."}});
        } else if (method == "notifications/initialized" || method == "notifications/cancelled") {
            // Notifications get no response.
        } else if (method == "ping") {
            if (hasId) respond(id, {});
        } else if (method == "tools/list") {
            if (!hasId) continue;
            QJsonArray listed;
            for (const mcp::Tool& t : catalog())
                listed << QJsonObject{{"name", t.name}, {"description", t.description}, {"inputSchema", t.inputSchema}};
            respond(id, {{"tools", listed}});
        } else if (method == "tools/call") {
            // A wait can block for up to an hour; run it off the read loop so
            // ping and tools/list stay responsive (clients health-check with
            // them). Replies carry their id, so finishing out of order is fine.
            if (hasId) startCall(id, params);
        } else if (hasId) {
            respondError(id, -32601, "Method not found: " + (method.isEmpty() ? QStringLiteral("<none>") : method));
        }
    }
    return finish();
}
