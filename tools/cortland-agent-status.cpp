// cortland-agent-status: called by agent hooks (Claude Code, Codex, Pi, agy, Grok)
// to tell Cortland what the agent is doing, and (`edit-gate`) to route a Claude
// Code, agy or Grok file edit through Cortland's approval desk. `busy` also tells an
// agent whose person asked for proof how to send it. A report also says what
// the agent is doing, as one of a few kinds (src/agentactivity.h): never the
// command or the path. docs/protocol.md §5–7.
//
// A hook must never disrupt the agent: every failure exits 0 silently, and
// the edit gate prints nothing when it can't get a decision, so the agent
// falls back to its own permission prompt. Grok in ask mode has that prompt
// turned off for edits, so there the gate says to show it (protocol §6.5).

#include "../src/agentactivity.h"
#include "../src/grokgate.h"
#include "../src/grokpayload.h"
#include "../src/pathutil.h"
#include "../src/proofask.h"
#include "agentancestry.h"
#include "ipcclient.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringDecoder>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <optional>
#include <unistd.h>

namespace {

constexpr int kProtocolVersion = 2;
constexpr int kProofAskMs = 1000;  // for Cortland's answers about the pane, all told
constexpr qsizetype kMaxBodyBytes = 4 * 1024 * 1024;
// How long Grok's gate waits for the person, from its start: Grok kills it at
// grokgate::kTimeoutSeconds, and then denies the edit.
constexpr int kGrokGateMs = (grokgate::kTimeoutSeconds - 10) * 1000;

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

// `activity`: what the agent is doing (agentactivity::fromPayload), or {}.
// `told`: the terminal has the status already, so only the activity counts.
bool reportOverSocket(const QString& status, const QJsonObject& activity, bool told) {
    const QString pane = qEnvironmentVariable("CORTLAND_PANE_ID");
    if (pane.isEmpty()) return false;
    QJsonObject request{
        {"action", "agent_status"}, {"pane_id", pane}, {"status", status}, {"protocol_version", kProtocolVersion}};
    if (!activity.isEmpty()) request["activity"] = activity;
    if (told) request["activity_only"] = true;
    return ipc::sendFireAndForget(request);
}

QByteArray procFile(pid_t pid, const char* name) {
    QFile f(QStringLiteral("/proc/%1/%2").arg(pid).arg(QLatin1String(name)));
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

pid_t parentOf(pid_t pid) {
    const auto process = agentancestry::readProcess(pid);
    return process ? process->parent : 0;
}

// Run by another agent in the pane, which then speaks for it.
bool isNested() { return agentancestry::isNested(getppid(), qgetenv("CORTLAND_PANE_ID")); }

// Claude Code's Stop with a background command still going (a Bash call run
// in the background, a Monitor): the turn ended, but Claude wakes again when
// that command exits, so the agent isn't done. Each Bash call is a child of
// the agent process that sources one of Claude's shell snapshots; a
// foreground one has already returned by the time Stop fires. A turn that
// ended on an API error (StopFailure) is done all the same: it needs the
// person, whatever still runs.
bool claudeHasBackgroundShell() {
    // The hook may run under `sh -c`: the agent is the first ancestor that
    // isn't a shell.
    pid_t agent = getppid();
    for (int hops = 0; hops < 3 && agent > 1; ++hops) {
        const QByteArray comm = procFile(agent, "comm").trimmed();
        if (comm != "sh" && comm != "bash" && comm != "dash" && comm != "zsh") break;
        agent = parentOf(agent);
    }
    if (agent <= 1) return false;
    const QDir tasks(QStringLiteral("/proc/%1/task").arg(agent));
    for (const QString& tid : tasks.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile f(tasks.filePath(tid + QStringLiteral("/children")));
        if (!f.open(QIODevice::ReadOnly)) continue;
        for (const QByteArray& child : f.readAll().split(' ')) {
            const pid_t pid = pid_t(child.trimmed().toInt());
            if (pid <= 0) continue;
            if (procFile(pid, "cmdline").contains("/shell-snapshots/snapshot-")) return true;
        }
    }
    return false;
}

void printLine(const QJsonObject& reply) {
    const QByteArray out = QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n';
    fwrite(out.constData(), 1, size_t(out.size()), stdout);
}

// Whether Cortland says the pane takes proof: it refuses a queue item's worker
// or reviewer (taskboard::isQueueTask), whose task task_status names. False
// when it can't tell, or Cortland doesn't answer in time.
bool paneTakesProof(const QString& pane) {
    QElapsedTimer clock;
    clock.start();
    const auto ask = [&](const QJsonObject& request) {
        QJsonObject reply;
        ipc::waitForLine(request, int(qMax<qint64>(0, kProofAskMs - clock.elapsed())), [&](const QByteArray& line) {
            reply = QJsonDocument::fromJson(line).object();
            return true;
        });
        return reply.value("ok").toBool() ? reply.value("result").toObject() : QJsonObject();
    };
    const QJsonObject info = ask({{"action", "pane_current"}, {"pane_id", pane}}).value("pane").toObject();
    if (info.isEmpty()) return false;
    const QString task = info.value("task").toString();
    if (task.isEmpty()) return true;  // nobody's worker
    const QJsonObject status = ask({{"action", "task_status"}, {"task", task}});
    return !status.isEmpty() && !status.contains("queue_item") && !status.contains("queue_root");
}

// The person asked for proof ("prove it"): tells the agent to send a proof
// card, as context for this turn. Claude Code and Codex take the same reply.
void noteProofAsk(const QJsonObject& payload) {
    if (payload.value("hook_event_name").toString() != "UserPromptSubmit") return;
    const QString prompt = payload.value("prompt").toString();
    if (!proof::personAsksForProof(prompt)) return;
    const QString pane = qEnvironmentVariable("CORTLAND_PANE_ID");
    if (pane.isEmpty() || !paneTakesProof(pane)) return;
    printLine({{"hookSpecificOutput",
                QJsonObject{{"hookEventName", "UserPromptSubmit"}, {"additionalContext", proof::cardNote()}}}});
}

// What a Grok hook has to say, or empty for nothing. Cortland's hook asks for
// `status`; the payload says what the event was about (protocol §7.6).
QString grokStatus(const QString& status, const QJsonObject& payload) {
    const QString event = payload.value("hook_event_name").toString();
    if (event == "Notification") {
        // Only these two wait for the person; the rest (idle_prompt,
        // task_complete, agent_error…) change nothing.
        const QString type = payload.value("notificationType").toString();
        return type == "permission_prompt" || type == "elicitation_dialog" ? status : QString();
    }
    // A subagent's turn and its session end through the same hooks: neither
    // is the pane's.
    if (grokpayload::fromSubagent(payload) && (status == "done" || status == "idle")) return {};
    if (event == "Stop") {
        // One more Stop runs as Grok exits, at the same time as SessionEnd.
        if (payload.value("reason").toString() != "end_turn") return {};
        // Grok wakes by itself when one of these ends.
        for (const QJsonValue& task : payload.value("backgroundTasks").toArray())
            if (task.toObject().value("status").toString() == "running") return "busy";
    }
    return status;
}

int runStatus(const QString& arg, bool grok) {
    QString status = canonical(arg);
    if (status.isEmpty()) {
        fputs("usage: cortland-agent-status busy|ready|done|idle|edit-gate\n", stderr);
        return 2;
    }
    // Read even when nothing is sent: the agent is writing it.
    const QJsonObject payload = QJsonDocument::fromJson(readStdin()).object();
    // Without `grok`, a Grok payload comes from Claude Code's settings, whose
    // hooks Grok runs too: Cortland's own Grok hooks speak for it.
    if (grok != grokpayload::is(payload)) return 0;
    if (isNested()) return 0;
    if (grok) {
        status = grokStatus(status, payload);
        if (status.isEmpty()) return 0;
    }
    // agy has no notification hook, but a question it puts to the user is a
    // tool call, so the any-tool `busy` hook sees it first (protocol §7.5).
    // PostToolUse has the same payload once it's answered: agy works again.
    if (status == "busy" && payload.value("hookEventName").toString() != "PostToolUse" &&
        payload.value("toolCall").toObject().value("name").toString() == "ask_question")
        status = "ready";
    // agy's Stop: with background work still going (a background command, a
    // subagent) the turn isn't over; agy resumes and stops again once that
    // work ends. A stop on an error or a limit needs the person, not a
    // "finished" notification.
    bool atPrompt = false;
    if (status == "done" && payload.contains("terminationReason")) {
        const QString reason = payload.value("terminationReason").toString();
        if (payload.value("fullyIdle") == false) status = "busy";
        else if (reason == "ERROR" || reason.startsWith("MAX_")) status = "ready";
    } else if (!grok && status == "done" && payload.contains("transcript_path") &&
               payload.value("hook_event_name").toString() != "StopFailure" && claudeHasBackgroundShell()) {
        status = "busy";
        // It sits at its prompt meanwhile, so a message can be typed there.
        // (Whether agy, above, would take one isn't known.)
        atPrompt = !payload.contains("agent_id");
    }
    // Claude Code's idle reminder ("waiting for your input") is a
    // Notification hook too, but it isn't a new question.
    if (status == "ready") {
        const QString message = payload.value("message").toString();
        if (message.contains("waiting for your input", Qt::CaseInsensitive)) return 0;
        // Under a machine reviewer, a permission request is the reviewer's to
        // answer, not the person's.
        if (qEnvironmentVariable("CORTLAND_ACTIVE_APPROVAL_REVIEWER") == "auto_review") status = "gated";
    }
    QJsonObject activity =
        status == "busy" ? agentactivity::fromPayload(payload, true, qEnvironmentVariable("HOME")) : QJsonObject();
    if (atPrompt) activity["at_prompt"] = true;
    // agy has no permission hook either, and asks after this one: Cortland
    // watches the screen for its menu while the tool runs.
    if (status == "busy" && payload.value("hookEventName").toString() == "PreToolUse") status = "gated";
    const bool told = reportOverTty(status);
    if (!told || !activity.isEmpty()) reportOverSocket(status, activity, told);
    // Grok drops what a UserPromptSubmit hook prints.
    if (status == "busy" && !grok) noteProofAsk(payload);
    return 0;
}

QString expandTilde(const QString& p) { return pathutil::expandHome(p); }

// One proposed edit in agent-neutral terms. Claude Code, agy and Grok name the
// same things differently (protocol §6.1, §7.5, §7.6).
struct Proposal {
    QString path;
    bool write = false;    // the whole file is replaced with `content`
    QString content;       // write
    QString from, to;      // edit
    bool replaceAll = false;
    bool mustNotExist = false;  // an agy write without Overwrite
    bool valid = false;
};

Proposal claudeProposal(const QJsonObject& payload) {
    Proposal p;
    const QString tool = payload.value("tool_name").toString();
    const QJsonObject input = payload.value("tool_input").toObject();
    p.path = input.value("file_path").toString();
    if (tool == "Write") {
        if (!input.value("content").isString()) return p;
        p.write = true;
        p.content = input.value("content").toString();
    } else if (tool == "Edit") {
        if (!input.value("new_string").isString()) return p;
        p.from = input.value("old_string").toString();
        p.to = input.value("new_string").toString();
        p.replaceAll = input.value("replace_all").toBool();
    } else {
        return p;
    }
    p.valid = true;
    return p;
}

// agy: {"toolCall":{"name":"write_file","args":{"Path","Content","Overwrite"}}}
// or {"name":"edit_file","args":{"Path","Target","Replacement","AllowMultiple"}}.
Proposal agyProposal(const QJsonObject& payload) {
    Proposal p;
    const QJsonObject call = payload.value("toolCall").toObject();
    const QString tool = call.value("name").toString();
    const QJsonObject args = call.value("args").toObject();
    p.path = args.value("Path").toString();
    if (tool == "write_file") {
        if (!args.value("Content").isString()) return p;
        p.write = true;
        p.content = args.value("Content").toString();
        p.mustNotExist = !args.value("Overwrite").toBool();
    } else if (tool == "edit_file") {
        if (!args.value("Replacement").isString()) return p;
        p.from = args.value("Target").toString();
        p.to = args.value("Replacement").toString();
        p.replaceAll = args.value("AllowMultiple").toBool();
    } else {
        return p;
    }
    p.valid = true;
    return p;
}

// Grok: Claude's field names with its own tool names. Its other edit tools
// (hashline_edit, and StrReplace, Write, EditNotebook and Delete of its Cursor
// agent) have other fields, and no card.
Proposal grokProposal(const QJsonObject& payload) {
    if (payload.value("toolInputTruncated").toBool()) return {};
    const QString tool = payload.value("tool_name").toString();
    const QJsonObject input = payload.value("tool_input").toObject();
    // Grok opens the path without the quotes and spaces around it, so the card
    // would name another file.
    const QString path = input.value("file_path").toString();
    const auto stray = [](QChar c) { return c.isSpace() || c == u'"' || c == u'\'' || c == u'`'; };
    if (path.isEmpty() || stray(path.front()) || stray(path.back())) return {};
    QJsonObject call = payload;
    if (tool == "search_replace") call["tool_name"] = "Edit";
    else if (tool == "write") call["tool_name"] = "Write";
    else return {};
    return claudeProposal(call);
}

void printDecision(bool bare, bool accepted, const QString& reason) {
    // Claude Code wants hookSpecificOutput; agy and Grok a bare decision.
    const QJsonObject decision =
        bare ? QJsonObject{{"decision", accepted ? "allow" : "deny"}, {"reason", reason}}
             : QJsonObject{{"hookSpecificOutput", QJsonObject{{"hookEventName", "PreToolUse"},
                                                              {"permissionDecision", accepted ? "allow" : "deny"},
                                                              {"permissionDecisionReason", reason}}}};
    printLine(decision);
}

// No decision from Cortland: why, for a prompt of Grok's own.
std::nullopt_t undecided(QString* why, const QString& reason) {
    *why = reason;
    return std::nullopt;
}

struct Verdict {
    bool accepted = false;
    QString reason;
};

// The person's answer about the edit in `payload`, or nothing and why not.
std::optional<Verdict> reviewEdit(const QJsonObject& payload, bool grok, bool mustAsk, int timeoutMs, QString* why) {
    // agy's payload is camelCase and carries the call as toolCall.
    const bool agy = !grok && payload.value("toolCall").isObject();
    const Proposal proposal = grok ? grokProposal(payload) : agy ? agyProposal(payload) : claudeProposal(payload);
    if (!proposal.valid) return undecided(why, QStringLiteral("Cortland has no review card for this kind of change."));
    QString path = expandTilde(proposal.path);
    if (path.isEmpty()) return undecided(why, QStringLiteral("Cortland couldn't tell which file this changes."));
    if (!path.startsWith('/')) {
        const QString cwd = payload.value("cwd").toString();
        if (!cwd.startsWith('/')) return undecided(why, QStringLiteral("Cortland couldn't tell which file this changes."));
        path = QDir(cwd).filePath(path);
    }

    QString oldText;
    QFile file(path);
    // agy refuses a write over an existing file without Overwrite; nothing to
    // review there.
    if (proposal.mustNotExist && file.exists()) return undecided(why, {});
    if (file.exists()) {
        if (file.size() > kMaxBodyBytes) return undecided(why, QStringLiteral("The file is too large to review in Cortland."));
        if (!file.open(QIODevice::ReadOnly)) return undecided(why, QStringLiteral("Cortland couldn't read the file."));
        const QByteArray data = file.readAll();
        // Anything that isn't UTF-8 is treated as binary and left to the agent.
        QStringDecoder decode(QStringDecoder::Utf8);
        oldText = decode(data);
        if (decode.hasError()) return undecided(why, QStringLiteral("The file isn't text, so Cortland can't show the change."));
    }

    QString newText;
    if (proposal.write) {
        newText = proposal.content;
    } else {
        if (proposal.from.isEmpty() || !oldText.contains(proposal.from))
            return undecided(why, QStringLiteral("Cortland didn't find the text to replace in the file."));
        newText = oldText;
        if (proposal.replaceAll) newText.replace(proposal.from, proposal.to);
        else newText.replace(newText.indexOf(proposal.from), proposal.from.size(), proposal.to);
    }
    if (oldText == newText) return undecided(why, QStringLiteral("Cortland sees no change to review."));
    if (newText.toUtf8().size() > kMaxBodyBytes) return undecided(why, QStringLiteral("The file is too large to review in Cortland."));

    QJsonObject request{{"action", "show_diff"}, {"path", path}, {"old", oldText}, {"new", newText}};
    const QString pane = qEnvironmentVariable("CORTLAND_PANE_ID");
    if (!pane.isEmpty()) request["pane_id"] = pane;
    if (mustAsk) request["must_review"] = true;  // not accepted for nobody as Cortland closes
    std::optional<QJsonObject> response;
    if (grok) {
        const auto outcome = ipc::waitForLine(request, timeoutMs, [&](const QByteArray& line) {
            response = QJsonDocument::fromJson(line).object();
            return true;
        });
        if (outcome == ipc::WaitOutcome::TimedOut) return undecided(why, QStringLiteral("Nobody answered in Cortland in time."));
    } else {
        response = ipc::send(request);
    }
    if (!response) return undecided(why, QStringLiteral("Cortland didn't answer."));
    if (!response->value("ok").toBool() || !response->value("accepted").isBool())
        return undecided(why, QStringLiteral("Cortland couldn't review this change."));

    if (response->value("accepted").toBool()) return Verdict{true, QStringLiteral("Approved in Cortland")};
    return Verdict{false, QStringLiteral("The user rejected this edit to %1 in Cortland's review panel. Ask the user how "
                                         "to proceed instead of retrying the same edit.")
                              .arg(QFileInfo(path).fileName())};
}

int runEditGate(bool grok) {
    QElapsedTimer clock;
    clock.start();
    const QJsonObject payload = QJsonDocument::fromJson(readStdin()).object();
    // Grok's own prompt for edits is off (`--allow Edit`): with no decision the
    // edit would run, so the gate has Grok ask.
    const bool mustAsk = grok && qEnvironmentVariable("CORTLAND_GROK_EDIT_GATE") == "ask";
    std::optional<Verdict> verdict;
    QString why = QStringLiteral("Cortland didn't understand this change.");
    if (grok == grokpayload::is(payload)) {  // as in runStatus
        // Tests can't wait ten minutes; it never gets longer.
        bool given = false;
        const int shorter = qEnvironmentVariableIntValue("CORTLAND_GROK_GATE_MS", &given);
        const int budget = given && shorter > 0 ? qMin(shorter, kGrokGateMs) : kGrokGateMs;
        verdict = reviewEdit(payload, grok, mustAsk, int(qMax<qint64>(0, budget - clock.elapsed())), &why);
    }
    if (verdict) printDecision(grok || payload.value("toolCall").isObject(), verdict->accepted, verdict->reason);
    else if (mustAsk) printLine({{"decision", "ask"}, {"reason", why}});
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);  // an agent that stopped reading: exit 0 all the same
    const QString arg = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QString();
    // Cortland's Grok hooks say whose they are.
    const bool grok = argc > 2 && qstrcmp(argv[2], "grok") == 0;
    // A nested agent's edits are gated too: only its status isn't the pane's.
    if (arg == "edit-gate") return runEditGate(grok);
    // For the grok launchers, which turn Grok's own prompt off if this is 0.
    if (arg == "gate-installed") return grok && grokgate::installed(qEnvironmentVariable("HOME")) ? 0 : 1;
    // For Pi's extension, which writes its status to the terminal itself.
    if (arg == "nested") {
        fputs(isNested() ? "yes\n" : "no\n", stdout);
        return 0;
    }
    return runStatus(arg, grok);
}
