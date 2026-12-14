#pragma once

#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <functional>

// Messages between panes: one agent reporting to another, and Cortland
// reporting a worker's exit to the pane that started it. Cortland, not the
// sender, writes the envelope, so a message's `from` can be trusted:
//
//   <cortland from="reviewer">One leftover: plugins.astro:6 …</cortland>
//
// The receiving agent reads it as a report from another agent, not as the
// person's own instruction.
namespace agentmail {

// How a pane is named in an envelope: its name, else "#" and its short id
// ("#482").
QString label(const QString& name, const QString& shortId);

// The text as it goes inside an envelope: control characters other than
// newline and tab removed, anything that would open or close an envelope
// defused, and at most 16000 characters (cut with a marker).
QString clean(const QString& text);

// `text` in an envelope from `from` (`from` empty: Cortland itself, with no
// from attribute).
QString wrap(const QString& from, const QString& text);
// The same, with more attributes after `from`, e.g. {{"task","tk3f9"},{"kind","question"}}.
QString wrap(const QString& from, const QString& text, const QList<QPair<QString, QString>>& attributes);

// The last `count` non-blank lines of a screen, trimmed and joined with
// " · ", at most `maxChars` characters (the start is cut, with "…").
QString lastLines(const QString& screen, int count = 3, int maxChars = 300);

// What Cortland tells a lead when its worker's program ends: "exited 0.
// Last lines: … Read more: cortland-ctl pane read <readTarget>". A code
// below 0 means the program couldn't start or was ended by Cortland.
QString exitReport(int exitCode, const QString& screen, const QString& readTarget);

// The pane a process runs in: follow `parentOf` from `pid` up the process
// tree until reaching a pane's own process (`panePids`: pid -> pane id).
// Empty when the process isn't inside any pane (a terminal outside
// Cortland), or after 64 steps.
QString paneForPid(qint64 pid, const QHash<qint64, QString>& panePids, const std::function<qint64(qint64)>& parentOf);

// A process's parent from /proc/<pid>/stat; 0 when unknown.
qint64 procParent(qint64 pid);

// --- Typing mail into an agent's input box --------------------------------
//
// Mail is typed into the receiving agent's own input box, which is also the
// person's. It goes only when nothing else is there and the agent can take a
// prompt, and it counts as sent only once the agent starts on it.

// Whether the pane's input box may hold unsent text after `input` (bytes the
// person typed): printable text leaves some; Enter (outside a paste), Ctrl-C
// and Ctrl-U clear it. Escape sequences (arrows, focus, mouse) change
// nothing; text pasted with bracketed paste counts as typed.
bool inputLeavesDraft(const QByteArray& input, bool draftBefore);

// The pane as Cortland sees it just before typing mail into it.
struct MailGate {
    bool agent = false;             // an agent runs there (DaemonSession::runsAgent)
    QString state;                  // its state: idle, working, ready, done
    bool hookAuthoritative = false; // its hooks report that state
    bool promptOnScreen = false;    // a question (permission, menu) shows on screen
    bool draft = false;             // its input box may hold unsent text
    qint64 msSinceInput = -1;       // since the person last typed there (-1: never)
};

// Why mail can't be typed into the pane yet (empty: it can). `human` says
// whether it waits on the person (their text in the box, their typing, a
// prompt only they can answer) rather than on the agent finishing its turn.
struct MailHold {
    QString why;
    bool human = false;
};
MailHold mailHold(const MailGate& gate);

// The bytes that type `envelope` into an agent: inside bracketed paste when
// the agent asked for it, so none of its newlines can submit early.
QByteArray pasteBytes(const QString& envelope, bool bracketed);

// Whether a pane's output last turned bracketed paste on (CSI ? 2004 h).
bool bracketedPasteOn(const QByteArray& output);

}  // namespace agentmail
