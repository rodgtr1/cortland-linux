#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

// What an agent is doing right now, in one of a few plain phrases ("Running
// tests"), from what its hooks already tell cortland-agent-status
// (docs/protocol.md §7.6).
//
// The helper turns a tool call into a kind here, before anything is sent: the
// command and the file's path stay in the hook, as they can hold secrets.
// cortlandd keeps a Tracker per pane, in memory; only how long tests ran is
// written down (an item's timeline, queuetimeline.h).
namespace agentactivity {

enum class Kind { Tests, Build, Read, Edit, Command, Tool, Thinking };
QString kindName(Kind k);  // "tests", as sent
std::optional<Kind> kindFromName(const QString& name);
QString phrase(Kind k);    // "Running tests"
// Whether a Tracker's `doing` is one that a queue item's row says too, not
// only its drawer: tests and builds. The rest change too often.
bool forRows(const QJsonObject& doing);

// ---- In the hook ----

// Tests and Build only when the command clearly is one; else Command.
// `checks`: the repository's configured ones, which are tests too.
Kind commandKind(const QString& command, const QStringList& checks = {});
// The strings a verify.toml's (or, with `tableOnly`, a config.toml's [verify]
// table's) values hold, its commands among them.
QStringList checkStrings(const QByteArray& toml, bool tableOnly = false);
// Those of the repository `dir` is in: its own verify.toml or, for a worktree
// without one, the main checkout's, and the person's config.toml.
QStringList configuredChecks(const QString& dir, const QString& home);
// What a hook's payload says, to send as agent_status's `activity`; {} when it
// says nothing of a tool or a turn, and for Codex: Cortland has no hook for
// the end of its tools, so what it started would be shown long after. `busy`: the turn goes on, though this is
// its Stop (a background command still runs).
QJsonObject fromPayload(const QJsonObject& payload, bool busy, const QString& home);

// ---- In cortlandd ----

class Tracker {
public:
    // Tests that ran, or (to == 0) that did for a time nobody can tell.
    struct TestRun {
        qint64 from = 0, to = 0;
        bool operator==(const TestRun&) const = default;
    };
    QList<TestRun> take(const QJsonObject& activity, qint64 nowMs);
    // The agent needs the person: whether an open tool goes on isn't known.
    void asked();
    // Its turn ended, or it did.
    QList<TestRun> ended();

    // {text, since} or {}.
    QJsonObject doing() const;

private:
    struct Open {
        QString id, stream;  // stream: which subagent's; empty for the agent's own
        Kind kind = Kind::Tool;
        qint64 since = 0;
        bool stale = false;  // its end may have been missed: not shown again
        bool asked = false;  // the time includes a wait for the person
    };
    void show(std::optional<Kind> kind, qint64 since, const QString& id = {});
    QList<TestRun> flush(const QString* stream);

    QList<Open> m_open;
    QStringList m_streamsEnded;  // a tool of theirs ended since their last start
    std::optional<Kind> m_kind;
    qint64 m_since = 0;
    QString m_id;
};

}  // namespace agentactivity
