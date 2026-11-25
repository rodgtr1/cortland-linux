#include "automation.h"

#include "ipcserver.h"
#include "terminalview.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QTimer>
#include <QSet>
#include <cmath>
#include <memory>

namespace {

Automation* g_instance = nullptr;
QString g_socketPath;

QString isoNow(const QDateTime& t = QDateTime::currentDateTimeUtc()) {
    return t.toUTC().toString(Qt::ISODateWithMs);
}

QJsonObject ok() { return {{"ok", true}}; }
QJsonObject ok(const QJsonObject& result) { return {{"ok", true}, {"result", result}}; }
QJsonObject fail(const QString& message) { return {{"ok", false}, {"error", message}}; }

bool isUuid(const QString& s) {
    static const QRegularExpression re(
        "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
    return re.match(s).hasMatch();
}

// Every key the protocol defines, with its JSON type. A wrong type anywhere
// rejects the whole request, as the Mac server's strict decoder does.
bool typesValid(const QJsonObject& r) {
    static const QStringList strings = {"action", "path", "old", "new", "cwd", "pane_id", "direction", "text",
                                        "key", "source", "since", "status", "match", "format", "worktree",
                                        "type", "telemetry", "url", "id"};
    static const QStringList bools = {"focus", "force", "backlog"};
    static const QStringList ints = {"lines", "timeout_ms", "protocol_version"};
    for (auto it = r.begin(); it != r.end(); ++it) {
        const QJsonValue v = it.value();
        if (v.isNull()) continue;
        if (strings.contains(it.key()) && !v.isString()) return false;
        if (bools.contains(it.key()) && !v.isBool()) return false;
        if (ints.contains(it.key())) {
            if (!v.isDouble() || std::floor(v.toDouble()) != v.toDouble()) return false;
        }
        if (it.key() == "command") {
            if (!v.isArray()) return false;
            for (const QJsonValue& e : v.toArray())
                if (!e.isString()) return false;
        }
    }
    return r.value("action").isString();
}

QString validatedDirectory(const QString& path) {
    if (!path.startsWith('/')) return {};
    const QFileInfo info(path);
    const QString resolved = info.canonicalFilePath();
    if (resolved.isEmpty() || !QFileInfo(resolved).isDir()) return {};
    return resolved;
}

// $ per million tokens, from the Mac app's rate card.
struct Rate { double input, output; };
const QList<QPair<QString, Rate>>& rates() {
    static const QList<QPair<QString, Rate>> r = {
        {"claude-opus-4-8", {5, 25}}, {"claude-opus-4-7", {5, 25}}, {"claude-opus-4-6", {5, 25}},
        {"claude-sonnet-4-6", {3, 15}}, {"claude-haiku-4-5", {1, 5}}, {"claude-fable-5", {10, 50}}};
    return r;
}

QJsonValue estimatedCost(const QVariantMap& u) {
    if (u.contains("reportedCostUSD")) return u.value("reportedCostUSD").toDouble();
    const QString model = u.value("model").toString();
    const Rate* best = nullptr;
    QString bestKey;
    for (const auto& [key, rate] : rates()) {
        if (key == model) { best = &rate; break; }
        if (model.startsWith(key) && (key.size() > bestKey.size() || (key.size() == bestKey.size() && key > bestKey))) {
            best = &rate;
            bestKey = key;
        }
    }
    if (!best) return QJsonValue();
    const double inR = best->input / 1e6, outR = best->output / 1e6;
    return u.value("inputTokens").toDouble() * inR + u.value("outputTokens").toDouble() * outR +
           u.value("cacheReadTokens").toDouble() * 0.1 * inR +
           u.value("cacheCreation5mTokens").toDouble() * 1.25 * inR +
           u.value("cacheCreation1hTokens").toDouble() * 2.0 * inR;
}

} // namespace

Automation::Automation(QObject* parent) : QObject(parent) { g_instance = this; }

Automation* Automation::instance() { return g_instance; }

QString Automation::socketPath() {
    return g_socketPath.isEmpty() ? QDir::homePath() + "/.config/cortland/cortland.sock" : g_socketPath;
}

void Automation::setSocketPath(const QString& path) { g_socketPath = path; }

void Automation::registerPane(TerminalView* view) {
    const QString id = view->paneId();
    if (id.isEmpty() || m_panes.value(id) == view) return;
    m_panes.insert(id, view);
    if (!m_order.contains(id)) m_order << id;
    // (Qt::UniqueConnection can't be used with a lambda; the check above
    // keeps a view from being connected twice.)
    connect(view, &TerminalView::agentStateChanged, this, [this, view] { onAgentState(view); });
    connect(view, &TerminalView::commandCompleted, this,
            [this, view](const QString& command, int exitCode, double duration, bool recorded) {
                QJsonObject e{{"type", "command"}, {"pane_id", view->paneId()}, {"exit_code", exitCode},
                              {"at", isoNow()}};
                if (!view->tabId().isEmpty()) e["tab_id"] = view->tabId();
                if (recorded || !command.isEmpty()) e["command"] = command;
                if (duration >= 0) e["duration"] = duration;
                broadcast(e);
            });
    connect(view, &QObject::destroyed, this, [this, id] {
        m_panes.remove(id);
        m_order.removeAll(id);
    });
}

TerminalView* Automation::pane(const QString& id) const { return m_panes.value(id.toLower()).data(); }

QList<TerminalView*> Automation::panes() const {
    QList<TerminalView*> out;
    for (const QString& id : m_order)
        if (auto* v = m_panes.value(id).data()) out << v;
    return out;
}

int Automation::tabPaneCount(const QString& tabId) const {
    int n = 0;
    for (TerminalView* v : panes())
        if (v->tabId() == tabId) ++n;
    return n;
}

QJsonObject Automation::paneInfo(TerminalView* v) const {
    QJsonObject o{{"pane_id", v->paneId()}, {"tab_id", v->tabId()}, {"type", "terminal"},
                  {"focused", v->paneId() == m_currentPaneId}, {"agent_status", v->agentState()}};
    const QString cwd = v->workingDirectory();
    if (!cwd.isEmpty() && cwd != "~") o["cwd"] = cwd;
    if (v->processId() > 0) o["process_id"] = qint64(v->processId());
    return o;
}

void Automation::tabTitleChanged(const QString& tabId, const QString& title) { m_tabTitles[tabId] = title; }

// --- events -------------------------------------------------------------------------

void Automation::onAgentState(TerminalView* view) {
    if (view->tabId().isEmpty()) return;
    const QJsonObject e{{"type", "agent_state"}, {"pane_id", view->paneId()}, {"tab_id", view->tabId()},
                        {"state", view->agentState()}, {"at", isoNow(view->agent()->changedAt())}};
    m_lastAgentEvent.insert(view->paneId(), e);
    emit agentStatesChanged();
    broadcast(e);
}

void Automation::emitDiffEvent(const QString& path, const QString& decision) {
    broadcast({{"type", "diff"}, {"path", path}, {"decision", decision}, {"at", isoNow()}});
}

static bool passes(const QJsonObject& e, const QString& paneId, const QString& type) {
    if (e.value("type").toString() == "hello") return true;
    if (!type.isEmpty() && e.value("type").toString() != type) return false;
    if (!paneId.isEmpty() && e.value("pane_id").toString() != paneId) return false;
    return true;
}

void Automation::broadcast(const QJsonObject& event) {
    for (int i = m_subscribers.size() - 1; i >= 0; --i) {
        Subscriber& s = m_subscribers[i];
        if (!s.connection || s.connection->closed()) {
            m_subscribers.removeAt(i);
            continue;
        }
        if (passes(event, s.paneId, s.type) && !s.connection->streamLine(event)) m_subscribers.removeAt(i);
    }
}

void Automation::subscribe(IpcConnection* c, const QJsonObject& r) {
    m_subscribers.erase(std::remove_if(m_subscribers.begin(), m_subscribers.end(),
                                       [](const Subscriber& s) { return !s.connection || s.connection->closed(); }),
                        m_subscribers.end());
    if (m_subscribers.size() >= 64) {
        c->reply(fail("Too many event subscribers"));
        return;
    }
    Subscriber s{c, r.value("pane_id").toString().toLower(), r.value("type").toString().left(64)};
    if (!c->beginStream()) return;
    // hello and the backlog go out before any live event can interleave;
    // everything here runs on one thread, so that holds by construction.
    if (!c->streamLine({{"type", "hello"}, {"at", isoNow()}})) return;
    if (r.value("backlog").toBool(true)) {
        QStringList ids = m_lastAgentEvent.keys();
        ids.sort();
        for (const QString& id : ids) {
            const QJsonObject e = m_lastAgentEvent.value(id);
            if (passes(e, s.paneId, s.type) && !c->streamLine(e)) return;
        }
    }
    connect(c, &IpcConnection::hungUp, this, [this](IpcConnection* gone) {
        for (int i = m_subscribers.size() - 1; i >= 0; --i)
            if (m_subscribers[i].connection == gone) m_subscribers.removeAt(i);
    });
    m_subscribers << s;
}

// --- waits ----------------------------------------------------------------------------

void Automation::waitAgentStatus(IpcConnection* c, TerminalView* view, const QString& status, int timeoutMs) {
    if (view->agentState() == status) {
        c->reply(ok({{"matched", true}}));
        return;
    }
    QPointer<IpcConnection> conn(c);
    auto* timer = new QTimer(c);
    timer->setSingleShot(true);
    auto done = std::make_shared<bool>(false);
    auto finish = [conn, done, timer](const QJsonObject& response) {
        if (*done) return;
        *done = true;
        timer->stop();
        if (conn) conn->reply(response);
    };
    connect(view, &TerminalView::agentStateChanged, c, [view, status, finish] {
        if (view->agentState() == status) finish(ok({{"matched", true}}));
    });
    connect(view, &QObject::destroyed, c, [finish] { finish(fail("Pane closed while waiting")); });
    connect(timer, &QTimer::timeout, c, [finish] { finish(ok({{"matched", false}})); });
    timer->start(timeoutMs);
}

void Automation::waitOutput(IpcConnection* c, TerminalView* view, const QString& match, int timeoutMs) {
    if (view->outputContains(match)) {
        c->reply(ok({{"matched", true}}));
        return;
    }
    QPointer<IpcConnection> conn(c);
    auto* timer = new QTimer(c);
    timer->setSingleShot(true);
    auto done = std::make_shared<bool>(false);
    // The last match.size()-1 characters carry over, so a match split across
    // two chunks is still found.
    auto carry = std::make_shared<QString>(view->matcherText().right(match.size() - 1));
    auto finish = [conn, done, timer](const QJsonObject& response) {
        if (*done) return;
        *done = true;
        timer->stop();
        if (conn) conn->reply(response);
    };
    connect(view, &TerminalView::matcherOutput, c, [match, carry, finish](const QString& chunk) {
        const QString text = *carry + chunk;
        if (text.contains(match)) {
            finish(ok({{"matched", true}}));
            return;
        }
        *carry = text.right(match.size() - 1);
    });
    connect(view, &QObject::destroyed, c, [finish] { finish(fail("Pane closed while waiting")); });
    connect(timer, &QTimer::timeout, c, [finish] { finish(ok({{"matched", false}})); });
    timer->start(timeoutMs);
}

// --- structural replies from QML --------------------------------------------------------

void Automation::splitDone(int requestId, const QString& newPaneId, const QString& error) {
    QPointer<IpcConnection> c = m_pendingSplits.take(requestId);
    if (!c) return;
    if (!error.isEmpty()) {
        c->reply(fail(error));
        return;
    }
    // The new view registers itself when QML creates it; give it a turn.
    QTimer::singleShot(0, this, [this, c, newPaneId] {
        if (!c) return;
        TerminalView* v = pane(newPaneId);
        c->reply(v ? ok({{"pane", paneInfo(v)}}) : fail("Unable to split pane (the tab may be at its pane limit)"));
    });
}

// --- dispatch ---------------------------------------------------------------------------

void Automation::handle(IpcConnection* c, const QByteArray& line) {
    const QByteArray trimmed = line.trimmed();
    if (trimmed.isEmpty()) {
        c->reply(fail("Empty or invalid request"));
        return;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject() || !typesValid(doc.object())) {
        c->reply(fail("Invalid JSON command"));
        return;
    }
    const QJsonObject r = doc.object();
    const QString action = r.value("action").toString();
    const QString paneId = r.value("pane_id").toString().toLower();
    auto invalid = [&] { c->reply(fail("Invalid arguments for command: " + action)); };
    auto terminal = [&]() -> TerminalView* {
        if (!isUuid(paneId)) return nullptr;
        return pane(paneId);
    };
    auto timeout = [&](int& out) {
        out = r.contains("timeout_ms") ? r.value("timeout_ms").toInt() : 30000;
        return out >= 1 && out <= 3600000;
    };

    if (action == "ping") return c->reply(ok());

    if (action == "events") return subscribe(c, r);

    if (action == "new_tab") {
        QString cwd = r.contains("cwd") ? validatedDirectory(r.value("cwd").toString()) : QString();
        QSet<QString> tabs;
        for (TerminalView* v : panes()) tabs.insert(v->tabId());
        if (tabs.size() >= 20) return c->reply(fail("Tab limit (20) reached; close a tab first"));
        emit newTabRequested(cwd);
        return c->reply(ok());
    }

    if (action == "agent_ready" || action == "agent_busy" || action == "agent_done" || action == "agent_idle")
        return c->reply(ok());  // legacy tab badge verbs; nothing on the wire depends on them

    if (action == "agent_status") {
        AgentStateDetector::State s;
        if (!isUuid(paneId) || !AgentStateDetector::stateForToken(r.value("status").toString(), s)) return invalid();
        TerminalView* v = pane(paneId);
        if (!v) return c->reply(fail("Terminal pane not found"));
        v->reportAgentStatus(r.value("status").toString(), r.value("protocol_version").toInt(0));
        return c->reply(ok());
    }

    if (action == "pane_list") {
        QJsonArray list;
        for (TerminalView* v : panes()) list << paneInfo(v);
        return c->reply(ok({{"panes", list}}));
    }

    if (action == "agent_list") {
        QJsonArray list;
        for (TerminalView* v : panes()) {
            if (v->agentState() == "idle") continue;
            QJsonObject a{{"pane_id", v->paneId()}, {"tab_id", v->tabId()},
                          {"tab", m_tabTitles.value(v->tabId())}, {"state", v->agentState()},
                          {"since_s", qMax<qint64>(0, v->agent()->changedAt().secsTo(QDateTime::currentDateTimeUtc()))}};
            const QVariantMap t = m_telemetry.value(v->paneId());
            QString model = t.value("model").toString();
            if (!model.isEmpty()) {
                model.remove(QRegularExpression("^claude-")).remove(QRegularExpression("-\\d{8}$"));
                model.replace(QRegularExpression("(\\d)-(\\d)"), "\\1.\\2");
                a["agent"] = model;
            }
            const QJsonValue cost = t.isEmpty() ? QJsonValue() : estimatedCost(t);
            if (!cost.isNull() && !cost.isUndefined()) a["cost_usd"] = cost;
            list << a;
        }
        return c->reply(ok({{"agents", list}}));
    }

    if (action == "pane_current") {
        if (r.contains("pane_id") && !isUuid(paneId)) return invalid();
        TerminalView* v = pane(r.contains("pane_id") ? paneId : m_currentPaneId);
        return c->reply(v ? ok({{"pane", paneInfo(v)}}) : fail("Pane not found"));
    }

    if (action == "pane_split") {
        const QString dir = r.value("direction").toString();
        if (!isUuid(paneId) || (dir != "right" && dir != "horizontal" && dir != "down" && dir != "vertical"))
            return invalid();
        QString cwd;
        if (r.contains("cwd")) {
            cwd = validatedDirectory(r.value("cwd").toString());
            if (cwd.isEmpty()) return invalid();
        }
        QStringList argv;
        if (r.contains("command")) {
            const QJsonArray a = r.value("command").toArray();
            if (a.isEmpty() || a.size() > 256) return invalid();
            for (const QJsonValue& v : a) {
                if (v.toString().size() > 32768) return invalid();
                argv << v.toString();
            }
        }
        if (r.contains("worktree"))
            return c->reply(fail("Worktree operation failed: worktrees are not available in this build yet"));
        TerminalView* source = pane(paneId);
        if (!source) return c->reply(fail("Pane not found"));
        if (tabPaneCount(source->tabId()) >= 4)
            return c->reply(fail("Unable to split pane (the tab may be at its pane limit)"));
        if (cwd.isEmpty()) {
            const QString from = source->workingDirectory();
            if (!from.isEmpty() && from != "~") cwd = from;
        }
        const int id = m_nextRequest++;
        m_pendingSplits.insert(id, c);
        emit splitRequested(id, paneId, dir == "right" || dir == "horizontal" ? "row" : "column", cwd, argv,
                            r.value("focus").toBool(true));
        return;
    }

    if (action == "pane_focus") {
        if (!isUuid(paneId)) return invalid();
        TerminalView* v = pane(paneId);
        if (!v) return c->reply(fail("Pane not found"));
        emit focusRequested(paneId);
        return c->reply(ok({{"pane", paneInfo(v)}}));
    }

    if (action == "pane_close") {
        if (!isUuid(paneId)) return invalid();
        TerminalView* v = pane(paneId);
        if (!v || tabPaneCount(v->tabId()) <= 1)
            return c->reply(fail("Pane not found or cannot close the last pane"));
        emit closeRequested(paneId);
        return c->reply(ok());
    }

    if (action == "pane_send_text" || action == "pane_run") {
        if (!isUuid(paneId) || !r.value("text").isString() || r.value("text").toString().size() > 1000000)
            return invalid();
        TerminalView* v = terminal();
        if (!v) return c->reply(fail("Terminal pane not found"));
        v->sendText(r.value("text").toString());
        if (action == "pane_send_text") return c->reply(ok());
        // TUIs treat a burst of input as a paste and would swallow a carriage
        // return inside it, so Enter goes separately after a pause.
        QPointer<IpcConnection> conn(c);
        QPointer<TerminalView> view(v);
        QTimer::singleShot(150, this, [conn, view] {
            if (view) view->sendText("\r");
            if (conn) conn->reply(ok());
        });
        return;
    }

    if (action == "pane_send_key") {
        const QString key = r.value("key").toString();
        if (!isUuid(paneId) || key.isEmpty()) return invalid();
        TerminalView* v = terminal();
        if (!v) return c->reply(fail("Terminal pane not found"));
        if (!v->sendKeyName(key)) return c->reply(fail("Unsupported key: " + key));
        return c->reply(ok());
    }

    if (action == "pane_read") {
        const QString source = r.contains("source") ? r.value("source").toString() : "visible";
        const QString format = r.contains("format") ? r.value("format").toString() : "text";
        const int lines = r.contains("lines") ? r.value("lines").toInt() : 0;
        const QString since = r.value("since").toString();
        if (!isUuid(paneId) || (source != "visible" && source != "recent") || (format != "text" && format != "json") ||
            (r.contains("lines") && (lines < 1 || lines > 10000)) || since.size() > 128)
            return invalid();
        TerminalView* v = terminal();
        if (!v) return c->reply(fail("Terminal pane not found"));
        if (format == "json") {
            QJsonArray list;
            for (const CommandRecord& rec : v->commandRecords(lines)) {
                QJsonObject o{{"command", rec.command}, {"exit_code", rec.exitCode}, {"output", rec.output}};
                if (rec.duration >= 0) o["duration"] = rec.duration;
                list << o;
            }
            return c->reply(ok({{"commands", list}}));
        }
        if (source == "recent") {
            const TerminalView::RecentRead read = v->readRecent(lines, since);
            QJsonObject result{{"text", read.text}, {"cursor", read.cursor}};
            if (read.truncated) result["truncated"] = true;
            return c->reply(ok(result));
        }
        return c->reply(ok({{"text", v->readVisible(lines)}}));
    }

    if (action == "wait_agent_status") {
        const QString status = r.value("status").toString();
        int t = 0;
        if (!isUuid(paneId) || !QStringList{"idle", "working", "ready", "done"}.contains(status) || !timeout(t))
            return invalid();
        TerminalView* v = pane(paneId);
        if (!v) return c->reply(fail("Pane not found"));
        return waitAgentStatus(c, v, status, t);
    }

    if (action == "wait_output") {
        const QString match = r.value("match").toString();
        int t = 0;
        if (!isUuid(paneId) || match.isEmpty() || match.size() > 16384 || !timeout(t)) return invalid();
        TerminalView* v = terminal();
        if (!v) return c->reply(fail("Terminal pane not found"));
        return waitOutput(c, v, match, t);
    }

    if (action == "report_telemetry" || action == "reset_telemetry") {
        if (!isUuid(paneId)) return invalid();
        QVariantMap usage;
        if (action == "report_telemetry") {
            const QJsonDocument t = QJsonDocument::fromJson(r.value("telemetry").toString().toUtf8());
            if (!t.isObject()) return invalid();
            for (const char* k : {"inputTokens", "outputTokens", "cacheReadTokens", "cacheCreation5mTokens",
                                  "cacheCreation1hTokens", "assistantResponses", "userPrompts", "contextTokens"})
                if (!t.object().value(k).isDouble()) return invalid();
            usage = t.object().toVariantMap();
            m_telemetry.insert(paneId, usage);
        } else {
            m_telemetry.remove(paneId);
        }
        // Usage for panes that are gone is dropped; the reporter is kept.
        for (const QString& id : m_telemetry.keys())
            if (id != paneId && !pane(id)) m_telemetry.remove(id);
        TerminalView* v = pane(paneId);
        QJsonObject e{{"type", "telemetry"}, {"pane_id", paneId}, {"at", isoNow()},
                      {"input_tokens", qint64(usage.value("inputTokens").toLongLong() +
                                              usage.value("cacheCreation5mTokens").toLongLong() +
                                              usage.value("cacheCreation1hTokens").toLongLong() +
                                              usage.value("cacheReadTokens").toLongLong())},
                      {"output_tokens", qint64(usage.value("outputTokens").toLongLong())},
                      {"turns", qint64(usage.value("userPrompts").toLongLong())}};
        if (v && !v->tabId().isEmpty()) e["tab_id"] = v->tabId();
        if (usage.contains("model")) e["model"] = usage.value("model").toString();
        const QJsonValue cost = usage.isEmpty() ? QJsonValue() : estimatedCost(usage);
        if (cost.isDouble()) e["cost_usd"] = cost;
        emit telemetryChanged(paneId);
        broadcast(e);
        return c->reply(ok());
    }

    if (action == "show_diff") {
        const QString path = r.value("path").toString();
        if (!path.startsWith('/') || !r.value("old").isString() || !r.value("new").isString()) return invalid();
        // No approval desk in this build yet: answering with an error makes
        // both edit-gate clients fall back to the agent's own prompt, rather
        // than approving anything silently.
        return c->reply(fail("The approval desk is not available in this build yet"));
    }

    if (action == "worktree_list" || action == "worktree_remove" || action == "worktree_prune")
        return c->reply(fail("Worktree operation failed: worktrees are not available in this build yet"));

    if (action == "extension_validate" || action == "extension_install" || action == "extension_update")
        return c->reply(fail("Extensions are not available in this build yet"));

    c->reply(fail("Unknown command: " + action));
}
