#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QPair>
#include <QString>
#include <functional>

// Messages between panes: one agent reporting to another, and Cortland
// reporting a worker's exit to the pane that started it. Cortland, not the
// sender, writes the envelope, so its `from` is reliable against mistakes and
// simple injection. It isn't a security boundary: an unsandboxed agent can
// still type plain words into another.
//
//   <cortland from="reviewer">One leftover: plugins.astro:6 …</cortland>
//
// The receiving agent reads it as a report from another agent, not as the
// person's own instruction.
namespace agentmail {

// How a pane is named in an envelope: its name, else "#" and its short id
// ("#482").
QString label(const QString& name, const QString& shortId);

// Text typed into an agent by pane_run or pane_send_text: what would open or
// close an envelope ("<cortland", "</cortland") has its "<" changed to "‹",
// and nothing else is touched. A tag split over two calls isn't caught.
QString defuseTags(QString text);

// The text as it goes inside an envelope: control characters other than
// newline and tab removed, anything that would open or close an envelope
// defused, and at most `max` characters (cut with a marker).
inline constexpr int kMaxText = 16000;
QString clean(const QString& text, int max = kMaxText);

// `text` in an envelope from `from` (`from` empty: Cortland itself, with no
// from attribute).
QString wrap(const QString& from, const QString& text);
// The same, with more attributes after `from`, e.g. {{"task","tk3f9"},{"kind","question"}}.
QString wrap(const QString& from, const QString& text, const QList<QPair<QString, QString>>& attributes, int max = kMaxText);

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

// What a pane's input box may hold, told from the keys sent to the pane:
// Cortland never reads the box itself. Keys it can't follow for certain (a
// cursor move, a completion, a word deleted) leave it holding text, so it can
// say "draft" over an empty box, until Enter, Ctrl-C or the person says
// otherwise; mail waits then rather than land on real words.
class InputBox {
public:
    // Where the keys go. Busy: Ctrl-C stops the agent's turn and leaves the
    // box as it is. AtMenu: a permission prompt or menu is over the box, so
    // an answer neither types there nor sends what's there.
    enum Where { AtPrompt, Busy, AtMenu };

    // Bytes sent to the pane as the person's (or pane_send_text's). Sequences
    // and pastes may be split over several calls. Returns whether a key was
    // pressed or text pasted: not for what the terminal sends by itself
    // (focus and mouse reports, replies to the program's queries).
    bool feed(const QByteArray& input, Where where = AtPrompt);

    // It may hold text nobody sent.
    bool draft() const { return m_below || m_text != Empty; }
    // The person's own typing may be part of it.
    bool typed() const { return m_typed && draft(); }
    // Counts up whenever text may have come into the box: the same number
    // later means none did.
    quint64 changes() const { return m_changes; }

    // It may hold mail Cortland typed.
    bool mail() const { return m_mail && draft(); }
    // All it may hold is mail Cortland typed: no key has reached it since,
    // and no turn began that may have been the agent taking it late.
    bool onlyMail() const { return mail() && !m_touched && !m_maybeTaken; }

    void clear();       // known empty
    void setUnknown();  // holds text whose length isn't known (Cortland's paste, a draft kept over a restart)
    // Cortland pressed Enter on that mail.
    bool enterPressed() const { return m_entered; }
    // Cortland typed its mail into it; `only`: with nothing else there.
    void mailTyped(bool only = true);
    // A turn began that Cortland wasn't waiting for: once Enter has been
    // pressed on its mail, that may be the agent taking it, or not.
    void turnBegan() { m_maybeTaken = m_maybeTaken || m_entered; }
    // Cortland pressed Enter on its own paste: until the agent takes it,
    // it's below whatever is typed next.
    void entered();
    void taken();

private:
    enum Text { Empty, Counted, Unknown };
    void key(int code, int mods, Where where);
    void csi(const QByteArray& params, char final, Where where, bool& pressed);
    void addText(int chars = 1);
    void sentOrCleared(Where where);
    void edited();  // by a key whose effect on the text isn't known

    Text m_text = Empty;
    int m_chars = 0;           // Counted: at most this many are left
    bool m_newline = false;    // more than one line: Ctrl-U clears only one
    bool m_backslash = false;  // ends in a backslash: Enter adds a line
    bool m_below = false;      // text under m_text: not its to clear
    bool m_typed = false;
    bool m_mail = false;        // Cortland's mail went in
    bool m_touched = false;     // and a key was pressed there since
    bool m_entered = false;     // Cortland pressed Enter on it
    bool m_maybeTaken = false;  // and a turn began later
    bool m_atMenu = false;
    bool m_paste = false;      // inside a bracketed paste
    QByteArray m_pending;      // an escape sequence still coming in
    quint64 m_changes = 0;
};

// The box after `input`, at the agent's prompt (InputBox, in one go).
bool inputLeavesDraft(const QByteArray& input, bool draftBefore);

// The pane as Cortland sees it just before typing mail into it.
struct MailGate {
    bool agent = false;             // an agent runs there (DaemonSession::runsAgent)
    QString state;                  // its state: idle, working, ready, done
    bool hookAuthoritative = false; // its hooks report that state
    bool waitsAtPrompt = false;     // working, but only on a background command: it's at its prompt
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
// Whether its agent is in the middle of a turn.
inline bool midTurn(const MailGate& g) { return g.state == QLatin1String("working") && !g.waitsAtPrompt; }

// The bytes that type `envelope` into an agent: inside bracketed paste when
// the agent asked for it, so none of its newlines can submit early.
QByteArray pasteBytes(const QString& envelope, bool bracketed);

// Whether a pane's output last turned bracketed paste on (CSI ? 2004 h).
bool bracketedPasteOn(const QByteArray& output);

}  // namespace agentmail
