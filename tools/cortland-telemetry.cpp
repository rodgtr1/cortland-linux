// cortland-telemetry: run by an agent's Stop and SessionStart hooks. It reads
// the hook payload on stdin, which names the transcript, adds up the token
// usage in that transcript, and reports it to Cortland tagged with
// CORTLAND_PANE_ID, the pane whose shell the hook ran in. docs/protocol.md
// §3.24, §3.25 and §7.4.
//
// Stop reports the usage after the turn that just finished. SessionStart
// (startup, /clear or resume) means the pane's old numbers no longer describe
// the session: a resumed transcript that already has billed turns is
// reported, and otherwise the pane's meter is blanked so the previous
// session's context bar doesn't stay on screen.
//
// A hook must never disrupt the agent: every failure exits 0 silently.

#include "../src/grokpayload.h"
#include "agentancestry.h"
#include "ipcclient.h"
#include "telemetrycore.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <optional>
#include <pwd.h>
#include <unistd.h>

namespace {

// The hook payload, or unset. Hooks always pipe it in; a terminal on stdin
// means someone ran this by hand, and reading would block them.
std::optional<QJsonObject> hookPayload() {
    if (isatty(STDIN_FILENO)) return std::nullopt;
    QFile in;
    if (!in.open(stdin, QIODevice::ReadOnly)) return std::nullopt;
    const QByteArray data = in.readAll();
    if (data.isEmpty()) return std::nullopt;
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) return std::nullopt;
    return doc.object();
}

// Expands a leading ~ or ~user the way NSString's expandingTildeInPath does,
// leaving the path alone when the user is unknown.
QString expandTilde(const QString& path) {
    if (!path.startsWith('~')) return path;
    const qsizetype slash = path.indexOf('/');
    const QString user = path.mid(1, slash < 0 ? -1 : slash - 1);
    const QString rest = slash < 0 ? QString() : path.mid(slash);
    if (user.isEmpty()) return QDir::homePath() + rest;
    const passwd* entry = getpwnam(user.toLocal8Bit().constData());
    if (!entry || !entry->pw_dir) return path;
    return QFile::decodeName(entry->pw_dir) + rest;
}

// Claude Code sends transcript_path. Codex sends that or
// agent_transcript_path, and agy sends camelCase transcriptPath. An empty
// transcript_path does not fall back to the other keys, which matches the Mac
// helper.
std::optional<QString> transcriptPath(const QJsonObject& payload) {
    QJsonValue value = payload.value("transcript_path");
    if (!value.isString()) value = payload.value("agent_transcript_path");
    if (!value.isString()) value = payload.value("transcriptPath");
    if (!value.isString() || value.toString().isEmpty()) return std::nullopt;
    return expandTilde(value.toString());
}

} // namespace

int main(int argc, char** argv) {
    // Outside a Cortland pane there is nobody to report to.
    const QString pane = qEnvironmentVariable("CORTLAND_PANE_ID");
    if (pane.isEmpty()) return 0;

    // The hook names the agent as its first argument; no argument means
    // Claude Code. It picks which transcript schema to parse.
    const telemetry::Agent agent =
        telemetry::agentFromName(argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("claude"));

    const auto payload = hookPayload();
    if (!payload) return 0;
    // Grok runs the hooks in Claude Code's settings too, without `grok`:
    // Cortland's own Grok hooks speak for it (docs/protocol.md §7.6).
    const bool forGrok = argc > 1 && qstrcmp(argv[1], "grok") == 0;
    if (forGrok != grokpayload::is(*payload)) return 0;
    // The pane's usage is its outermost agent's, not that of one it runs.
    if (agentancestry::isNested(getppid(), pane.toUtf8())) return 0;
    // agy names the event in camelCase, as it does every payload key.
    const QJsonValue event = payload->contains("hook_event_name") ? payload->value("hook_event_name")
                                                                  : payload->value("hookEventName");
    const bool isSessionStart = event.toString() == QLatin1StringView("SessionStart");

    std::optional<telemetry::TranscriptUsage> usage;
    const auto path = transcriptPath(*payload);
    if (path) usage = telemetry::aggregateFile(agent, *path);

    // The transcript and the agent that writes it ride along, so Cortland can
    // tell when a pane moves to a new session and title the one it's in
    // (docs/protocol.md §3.24). Older servers ignore both.
    auto withSession = [&](QJsonObject message) {
        if (path) {
            message["log_path"] = QDir::cleanPath(*path);
            message["agent"] = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("claude");
        }
        return message;
    };
    if (usage && usage->assistantResponses > 0) {
        // The usage travels as a JSON document inside a string field, not as a
        // nested object; the server decodes the string itself.
        ipc::sendFireAndForget(withSession({{"action", "report_telemetry"},
                                            {"pane_id", pane},
                                            {"telemetry", QString::fromUtf8(usage->toJsonString())}}));
    } else if (isSessionStart) {
        // A new or cleared session has no billed turns yet (or no transcript
        // at all), so the pane's old telemetry is cleared instead.
        ipc::sendFireAndForget(withSession({{"action", "reset_telemetry"}, {"pane_id", pane}}));
    }
    return 0;
}
