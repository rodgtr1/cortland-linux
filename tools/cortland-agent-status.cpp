// cortland-agent-status: called by agent hooks (Claude Code, Codex, Pi) to
// tell Cortland what the agent is doing, and (`edit-gate`) to route a Claude
// Code file edit through Cortland's approval desk. docs/protocol.md §5–7.
//
// A hook must never disrupt the agent: every failure exits 0 silently, and
// the edit gate prints nothing when it can't get a decision, so Claude Code
// falls back to its own permission prompt.

#include "ipcclient.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringDecoder>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

namespace {

constexpr int kProtocolVersion = 2;
constexpr qsizetype kMaxBodyBytes = 4 * 1024 * 1024;

QByteArray readStdin() {
    // Hooks always pipe their payload; a terminal here means someone ran this
    // by hand, and reading would block them.
    if (isatty(STDIN_FILENO)) return {};
    QFile in;
    if (!in.open(stdin, QIODevice::ReadOnly)) return {};
    return in.readAll();
}

// Canonical status for a token, or empty for an unknown one.
QString canonical(const QString& raw) {
    const QString t = raw.trimmed().toLower();
    if (t == "busy" || t == "working" || t == "running") return "busy";
    if (t == "ready" || t == "prompt" || t == "waiting" || t == "needs-user" || t == "needs_user") return "ready";
    if (t == "done" || t == "finished" || t == "complete") return "done";
    if (t == "idle" || t == "clear" || t == "reset") return "idle";
    if (t == "gated") return "gated";
    return {};
}

bool reportOverTty(const QString& status) {
    // Fails with ENXIO for a hook spawned without a controlling terminal,
    // which is how Claude Code runs them; the socket is the way around.
    const int fd = ::open("/dev/tty", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return false;
    const QByteArray seq = "\x1b]666;vte.ext.cortland.agent=" + status.toLatin1() + "\x1b\\";
    const bool ok = ::write(fd, seq.constData(), size_t(seq.size())) == seq.size();
    ::close(fd);
    return ok;
}

bool reportOverSocket(const QString& status) {
    const QString pane = qEnvironmentVariable("CORTLAND_PANE_ID");
    if (pane.isEmpty()) return false;
    return ipc::sendFireAndForget(
        {{"action", "agent_status"}, {"pane_id", pane}, {"status", status}, {"protocol_version", kProtocolVersion}});
}

int runStatus(const QString& arg) {
    QString status = canonical(arg);
    if (status.isEmpty()) {
        fputs("usage: cortland-agent-status busy|ready|done|idle|edit-gate\n", stderr);
        return 2;
    }
    // Claude Code's idle reminder ("waiting for your input") is a
    // Notification hook too, but it isn't a new question.
    if (status == "ready") {
        const QString message = QJsonDocument::fromJson(readStdin()).object().value("message").toString();
        if (message.contains("waiting for your input", Qt::CaseInsensitive)) return 0;
        // Under a machine reviewer, a permission request is the reviewer's to
        // answer, not the person's.
        if (qEnvironmentVariable("CORTLAND_ACTIVE_APPROVAL_REVIEWER") == "auto_review") status = "gated";
    }
    if (!reportOverTty(status)) reportOverSocket(status);
    return 0;
}

QString expandTilde(const QString& p) {
    if (p == "~") return QDir::homePath();
    if (p.startsWith("~/")) return QDir::homePath() + p.mid(1);
    return p;
}

int runEditGate() {
    const QJsonObject payload = QJsonDocument::fromJson(readStdin()).object();
    const QString tool = payload.value("tool_name").toString();
    const QJsonObject input = payload.value("tool_input").toObject();
    QString path = expandTilde(input.value("file_path").toString());
    if (path.isEmpty()) return 0;
    if (!path.startsWith('/')) {
        const QString cwd = payload.value("cwd").toString();
        if (!cwd.startsWith('/')) return 0;
        path = QDir(cwd).filePath(path);
    }

    QString oldText;
    QFile file(path);
    if (file.exists()) {
        if (file.size() > kMaxBodyBytes || !file.open(QIODevice::ReadOnly)) return 0;
        const QByteArray data = file.readAll();
        // Anything that isn't UTF-8 is treated as binary and left to the agent.
        QStringDecoder decode(QStringDecoder::Utf8);
        oldText = decode(data);
        if (decode.hasError()) return 0;
    }

    QString newText;
    if (tool == "Write") {
        if (!input.value("content").isString()) return 0;
        newText = input.value("content").toString();
    } else if (tool == "Edit") {
        const QString from = input.value("old_string").toString();
        const QString to = input.value("new_string").toString();
        if (from.isEmpty() || !input.value("new_string").isString() || !oldText.contains(from)) return 0;
        newText = oldText;
        if (input.value("replace_all").toBool()) newText.replace(from, to);
        else newText.replace(newText.indexOf(from), from.size(), to);
    } else {
        return 0;
    }
    if (oldText == newText || (oldText.isEmpty() && newText.isEmpty()) || newText.toUtf8().size() > kMaxBodyBytes)
        return 0;

    QJsonObject request{{"action", "show_diff"}, {"path", path}, {"old", oldText}, {"new", newText}};
    const QString pane = qEnvironmentVariable("CORTLAND_PANE_ID");
    if (!pane.isEmpty()) request["pane_id"] = pane;
    const auto response = ipc::send(request);
    if (!response || !response->value("ok").toBool() || !response->value("accepted").isBool()) return 0;

    const bool accepted = response->value("accepted").toBool();
    const QString reason =
        accepted ? QStringLiteral("Approved in Cortland")
                 : QStringLiteral("The user rejected this edit to %1 in Cortland's review panel. Ask the user how "
                                  "to proceed instead of retrying the same edit.")
                       .arg(QFileInfo(path).fileName());
    const QJsonObject decision{{"hookSpecificOutput",
                                QJsonObject{{"hookEventName", "PreToolUse"},
                                            {"permissionDecision", accepted ? "allow" : "deny"},
                                            {"permissionDecisionReason", reason}}}};
    const QByteArray out = QJsonDocument(decision).toJson(QJsonDocument::Compact);
    fwrite(out.constData(), 1, size_t(out.size()), stdout);
    fputc('\n', stdout);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const QString arg = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QString();
    if (arg == "edit-gate") return runEditGate();
    return runStatus(arg);
}
