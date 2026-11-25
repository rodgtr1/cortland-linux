#include "mcpcatalog.h"

#include "ipcclient.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>

namespace mcp {
namespace {

QString requireString(const QJsonObject& args, const QString& key) {
    const QJsonValue v = args.value(key);
    if (!v.isString() || v.toString().isEmpty()) throw ToolError{"Missing required string argument: " + key};
    return v.toString();
}

QJsonObject object(const QJsonObject& properties, const QStringList& required = {}) {
    QJsonObject schema{{"type", "object"}, {"properties", properties}};
    if (!required.isEmpty()) schema["required"] = QJsonArray::fromStringList(required);
    return schema;
}

QJsonObject str(const QString& description) { return {{"type", "string"}, {"description", description}}; }

const QJsonObject kPaneId = str("Pane ID from pane_list / pane_current / pane_split, or a pane's name, or the title "
                                "of a tab with one pane.");

void copyString(const QJsonObject& args, QJsonObject& request, const QString& from, const QString& to) {
    const QJsonValue v = args.value(from);
    if (v.isString() && !v.toString().isEmpty()) request[to] = v.toString();
}

int intOr(const QJsonObject& args, const QString& key, int fallback) {
    const QJsonValue v = args.value(key);
    return v.isDouble() ? v.toInt() : fallback;
}

} // namespace

QString prettyJson(const QJsonValue& value) {
    if (value.isArray()) return QString::fromUtf8(QJsonDocument(value.toArray()).toJson(QJsonDocument::Indented)).trimmed();
    if (value.isObject()) return QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Indented)).trimmed();
    return value.toVariant().toString();
}

QList<Tool> tools() {
    QList<Tool> list;

    list << Tool{"cortland_ping", "Check whether Cortland is running and reachable.", object({}),
                 [](const QJsonObject&) { return QJsonObject{{"action", "ping"}}; },
                 [](const QJsonObject&) { return QStringLiteral("Cortland is running."); }, {}};

    list << Tool{"cortland_pane_list",
                 "List every terminal pane across all tabs, with cwd, focus, and agent status. Start here to discover "
                 "pane IDs.",
                 object({}), [](const QJsonObject&) { return QJsonObject{{"action", "pane_list"}}; },
                 [](const QJsonObject& r) { return prettyJson(r.value("panes").isArray() ? r.value("panes") : QJsonArray()); },
                 {}};

    list << Tool{"cortland_agent_list",
                 "Fleet status for every agent pane in one call — the data the Agents sidebar tracks. Each row: "
                 "pane_id, tab_id, tab title, agent (model, when known), state (working/ready/done), since_s (seconds in "
                 "that state), cost_usd (when priced), and worktree branch (when the pane is on one). Idle panes are "
                 "omitted. Use this to poll many workers at once instead of walking pane_list.",
                 object({}), [](const QJsonObject&) { return QJsonObject{{"action", "agent_list"}}; },
                 [](const QJsonObject& r) { return prettyJson(r.value("agents").isArray() ? r.value("agents") : QJsonArray()); },
                 {}};

    list << Tool{"cortland_pane_current", "Get the focused pane, or a specific pane when pane_id is given.",
                 object({{"pane_id", kPaneId}}),
                 [](const QJsonObject& a) {
                     QJsonObject r{{"action", "pane_current"}};
                     if (a.value("pane_id").isString()) r["pane_id"] = a.value("pane_id").toString();
                     return r;
                 },
                 [](const QJsonObject& r) { return prettyJson(r.value("pane").isObject() ? r.value("pane") : QJsonObject()); },
                 {}};

    list << Tool{"cortland_new_tab", "Open a new terminal tab, optionally in a given working directory.",
                 object({{"cwd", str("Absolute directory to start in.")}}),
                 [](const QJsonObject& a) {
                     return QJsonObject{{"action", "new_tab"},
                                        {"cwd", a.value("cwd").isString() ? a.value("cwd").toString() : QDir::currentPath()}};
                 },
                 [](const QJsonObject&) { return QStringLiteral("Opened a new tab."); }, {}};

    list << Tool{"cortland_pane_split",
                 "Split a pane to create a new terminal beside it. Use --no-focus semantics by passing focus=false to "
                 "avoid stealing the user's focus. Pass command to launch a worker (e.g. [\"claude\"]).",
                 object({{"pane_id", kPaneId},
                         {"direction", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"right", "down"}},
                                                   {"description", "Split direction. Defaults to right."}}},
                         {"cwd", str("Absolute directory for the new pane.")},
                         {"command", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "string"}}},
                                                 {"description", "argv to launch in the new pane (e.g. [\"claude\", \"-p\", \"review tests\"])."}}},
                         {"focus", QJsonObject{{"type", "boolean"}, {"description", "Whether to focus the new pane. Defaults to true."}}},
                         {"name", str("A name for the new pane (e.g. \"reviewer\"), usable in place of its ID. Must "
                                      "be unique.")},
                         {"worktree", str("Branch name. Creates (or reuses) a git worktree for it from the source pane's "
                                          "repo and opens the new pane there — safe fan-out for parallel agents. "
                                          "Overrides cwd.")}},
                        {"pane_id"}),
                 [](const QJsonObject& a) {
                     QJsonObject r{{"action", "pane_split"},
                                   {"pane_id", requireString(a, "pane_id")},
                                   {"direction", a.value("direction").isString() ? a.value("direction").toString() : "right"},
                                   {"focus", a.value("focus").isBool() ? a.value("focus").toBool() : true}};
                     if (a.value("cwd").isString()) r["cwd"] = a.value("cwd").toString();
                     if (a.value("command").isArray() && !a.value("command").toArray().isEmpty())
                         r["command"] = a.value("command").toArray();
                     if (a.value("worktree").isString()) r["worktree"] = a.value("worktree").toString();
                     if (a.value("name").isString()) r["name"] = a.value("name").toString();
                     return r;
                 },
                 [](const QJsonObject& r) { return prettyJson(r.value("pane").isObject() ? r.value("pane") : QJsonObject()); },
                 {}};

    list << Tool{"cortland_pane_focus", "Bring a pane to the foreground and focus it.",
                 object({{"pane_id", kPaneId}}, {"pane_id"}),
                 [](const QJsonObject& a) { return QJsonObject{{"action", "pane_focus"}, {"pane_id", requireString(a, "pane_id")}}; },
                 [](const QJsonObject& r) { return prettyJson(r.value("pane").isObject() ? r.value("pane") : QJsonObject()); },
                 {}};

    list << Tool{"cortland_pane_close", "Close a pane. Do not close panes you did not create unless explicitly asked.",
                 object({{"pane_id", kPaneId}}, {"pane_id"}),
                 [](const QJsonObject& a) { return QJsonObject{{"action", "pane_close"}, {"pane_id", requireString(a, "pane_id")}}; },
                 [](const QJsonObject&) { return QStringLiteral("Closed the pane."); }, {}};

    list << Tool{"cortland_pane_send_text", "Type text into a pane without pressing Enter.",
                 object({{"pane_id", kPaneId}, {"text", str("Literal text to type.")}}, {"pane_id", "text"}),
                 [](const QJsonObject& a) {
                     return QJsonObject{{"action", "pane_send_text"},
                                        {"pane_id", requireString(a, "pane_id")},
                                        {"text", requireString(a, "text")}};
                 },
                 [](const QJsonObject&) { return QStringLiteral("Sent text."); }, {}};

    list << Tool{"cortland_pane_run", "Type a command into a pane and press Enter to run it.",
                 object({{"pane_id", kPaneId}, {"command", str("Command line to run.")}}, {"pane_id", "command"}),
                 [](const QJsonObject& a) {
                     return QJsonObject{{"action", "pane_run"},
                                        {"pane_id", requireString(a, "pane_id")},
                                        {"text", requireString(a, "command")}};
                 },
                 [](const QJsonObject&) { return QStringLiteral("Ran the command."); }, {}};

    list << Tool{"cortland_pane_send_key",
                 "Send a named key to a pane. Supported: enter, tab, esc, backspace, ctrl-c, ctrl-d, up, down, left, right.",
                 object({{"pane_id", kPaneId}, {"key", str("Named key, e.g. enter, ctrl-c, esc.")}}, {"pane_id", "key"}),
                 [](const QJsonObject& a) {
                     return QJsonObject{{"action", "pane_send_key"},
                                        {"pane_id", requireString(a, "pane_id")},
                                        {"key", requireString(a, "key")}};
                 },
                 [](const QJsonObject&) { return QStringLiteral("Sent key."); }, {}};

    list << Tool{
        "cortland_pane_read",
        "Read a pane's output, once. Never poll in a loop: block on cortland_wait_agent_status (a worker finishing) "
        "or cortland_wait_output (a specific line), then take ONE bounded read. source=visible (default; the screen, "
        "bounded and cheap) is the right source for a progress check. source=recent is a transcript of the pane's "
        "scrollback — use it when you genuinely need history. A source=recent read returns a `cursor`; pass it "
        "back as `since` to get only the output appended since, so a follow-up read is a delta, not the whole buffer "
        "again. On a stale cursor (evicted or a restarted shell) the reply is `truncated: true` with a full re-read, "
        "never an error. When the pane is running a full-screen program — which every agent CLI is — "
        "source=recent returns the scrollback from before that program started plus the screen as it now stands, "
        "and a `since` read returns that screen whenever anything has been written since the cursor (empty text when "
        "nothing has): a repaint overwrites cells in place, so there is no line-by-line delta to hand back. Set "
        "json=true for structured per-command records {command, exit_code, duration, output} built from "
        "shell-integration marks — easier to reason over than raw text. In visible reads, text wrapped in "
        "⟦suggested, not typed: …⟧ is an unaccepted autosuggest/placeholder rendered at the cursor "
        "— the user did NOT type it; it becomes real input only if accepted (typically via the right-arrow key).",
        object({{"pane_id", kPaneId},
                {"source", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"visible", "recent"}},
                                       {"description", "visible (default; the screen — prefer it for progress "
                                                       "checks) or recent (scrollback transcript, for history)."}}},
                {"lines", QJsonObject{{"type", "integer"},
                                      {"description", "Limit to the last N lines (text) or N command records (json)."}}},
                {"since", str("Cursor from a prior source=recent read; returns only output appended after it.")},
                {"json", QJsonObject{{"type", "boolean"}, {"description", "Return structured command records instead of raw text."}}}},
               {"pane_id"}),
        [](const QJsonObject& a) {
            QJsonObject r{{"action", "pane_read"},
                          {"pane_id", requireString(a, "pane_id")},
                          {"source", a.value("source").isString() ? a.value("source").toString() : "visible"}};
            if (a.value("lines").isDouble()) r["lines"] = a.value("lines").toInt();
            if (a.value("since").isString()) r["since"] = a.value("since").toString();
            if (a.value("json").toBool()) r["format"] = "json";
            return r;
        },
        [](const QJsonObject& r) {
            if (r.contains("commands")) return prettyJson(r.value("commands"));
            const QString text = r.value("text").toString();
            if (!r.value("cursor").isString()) return text;
            const QString cursor = r.value("cursor").toString();
            // The cursor goes last, so the model can pass it back as `since`.
            const QString note = r.value("truncated").toBool()
                                     ? QStringLiteral("[cursor: %1 — truncated: prior cursor was stale, this is a full re-read]").arg(cursor)
                                     : QStringLiteral("[cursor: %1]").arg(cursor);
            return text.isEmpty() ? note : text + "\n\n" + note;
        },
        {}};

    list << Tool{"cortland_wait_agent_status",
                 "Block until a pane's agent reaches a status (idle|working|ready|done) or the timeout elapses. After it "
                 "returns, read the pane rather than assuming success.",
                 object({{"pane_id", kPaneId},
                         {"status", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"idle", "working", "ready", "done"}},
                                                {"description", "Target agent status."}}},
                         {"timeout_ms", QJsonObject{{"type", "integer"}, {"description", "Timeout in milliseconds (default 30000)."}}}},
                        {"pane_id", "status"}),
                 [](const QJsonObject& a) {
                     return QJsonObject{{"action", "wait_agent_status"},
                                        {"pane_id", requireString(a, "pane_id")},
                                        {"status", requireString(a, "status")},
                                        {"timeout_ms", intOr(a, "timeout_ms", 30000)}};
                 },
                 [](const QJsonObject& r) {
                     return r.value("matched").toBool() ? QStringLiteral("Reached the requested agent status.")
                                                        : QStringLiteral("Timed out before reaching the requested agent status.");
                 },
                 {}};

    list << Tool{"cortland_wait_output",
                 "Block until a pane's output contains a substring or the timeout elapses. After it returns, read the pane "
                 "to see context.",
                 object({{"pane_id", kPaneId},
                         {"match", str("Substring to wait for.")},
                         {"timeout_ms", QJsonObject{{"type", "integer"}, {"description", "Timeout in milliseconds (default 30000)."}}}},
                        {"pane_id", "match"}),
                 [](const QJsonObject& a) {
                     return QJsonObject{{"action", "wait_output"},
                                        {"pane_id", requireString(a, "pane_id")},
                                        {"match", requireString(a, "match")},
                                        {"timeout_ms", intOr(a, "timeout_ms", 30000)}};
                 },
                 [](const QJsonObject& r) {
                     return r.value("matched").toBool() ? QStringLiteral("Matched the requested output.")
                                                        : QStringLiteral("Timed out before the output appeared.");
                 },
                 {}};

    list << Tool{
        "cortland_wait_event",
        "Block until the next Cortland event arrives, or the timeout elapses — the push alternative to polling "
        "wait_agent_status per pane. Optionally narrow by pane_id and/or event type: agent_state (a pane's agent "
        "changed status), command (a shell command finished), diff (a hook edit was queued/accepted/rejected), "
        "telemetry (token usage reported). Returns the event as JSON. Only events emitted after the call starts can "
        "match; current state is never replayed.",
        object({{"pane_id", kPaneId},
                {"type", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"agent_state", "command", "diff", "telemetry"}},
                                     {"description", "Only wait for this event type."}}},
                {"timeout_ms", QJsonObject{{"type", "integer"}, {"description", "Timeout in milliseconds (default 30000)."}}}}),
        [](const QJsonObject&) -> QJsonObject { throw ToolError{"cortland_wait_event runs through execute"}; },
        [](const QJsonObject&) { return QString(); },
        [](const QJsonObject& a) {
            QJsonObject request{{"action", "events"}, {"backlog", false}};
            copyString(a, request, "pane_id", "pane_id");
            copyString(a, request, "type", "type");
            QJsonObject matched;
            const auto outcome = ipc::waitForLine(request, intOr(a, "timeout_ms", 30000), [&](const QByteArray& line) {
                const QJsonObject e = QJsonDocument::fromJson(line).object();
                if (e.isEmpty() || e.value("type").toString() == "hello") return false;
                matched = e;
                return true;
            });
            if (outcome == ipc::WaitOutcome::Matched) return prettyJson(matched);
            if (outcome == ipc::WaitOutcome::TimedOut) return QStringLiteral("Timed out before a matching event arrived.");
            throw ToolError{"Cortland is not responding or closed the event stream. Is the app running?"};
        }};

    const QJsonObject cwdInRepo = str("Absolute directory inside the target repo. Defaults to the active pane's directory.");
    list << Tool{"cortland_worktree_list",
                 "List the git worktrees for the repository containing the given (or active pane's) directory. Returns "
                 "each worktree's branch, path, and head as JSON.",
                 object({{"cwd", cwdInRepo}}),
                 [](const QJsonObject& a) {
                     QJsonObject r{{"action", "worktree_list"}};
                     copyString(a, r, "cwd", "cwd");
                     return r;
                 },
                 [](const QJsonObject& r) {
                     return prettyJson(r.value("worktrees").isArray() ? r.value("worktrees") : QJsonArray());
                 },
                 {}};

    list << Tool{"cortland_worktree_remove",
                 "Remove the git worktree registered for a branch. Refuses a dirty or locked worktree unless force is set, "
                 "so an agent's uncommitted work isn't silently discarded.",
                 object({{"branch", str("Branch whose worktree to remove.")},
                         {"force", QJsonObject{{"type", "boolean"},
                                               {"description", "Remove even when the worktree is dirty or locked. Defaults to false."}}},
                         {"cwd", cwdInRepo}},
                        {"branch"}),
                 [](const QJsonObject& a) {
                     QJsonObject r{{"action", "worktree_remove"}, {"worktree", requireString(a, "branch")}};
                     if (a.value("force").toBool()) r["force"] = true;
                     copyString(a, r, "cwd", "cwd");
                     return r;
                 },
                 [](const QJsonObject&) { return QStringLiteral("Removed the worktree."); }, {}};

    list << Tool{"cortland_worktree_prune",
                 "Prune stale git worktree admin entries (bookkeeping for worktrees whose directories were deleted by "
                 "hand).",
                 object({{"cwd", cwdInRepo}}),
                 [](const QJsonObject& a) {
                     QJsonObject r{{"action", "worktree_prune"}};
                     copyString(a, r, "cwd", "cwd");
                     return r;
                 },
                 [](const QJsonObject& r) {
                     const QString t = r.value("text").toString();
                     return t.isEmpty() ? QStringLiteral("Nothing to prune.") : t;
                 },
                 {}};

    return list;
}

} // namespace mcp
