#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

#include <memory>

namespace cortlandd {

class ReplayBuffer;

// Headless libghostty-vt screen reader for cortlandd: renders a session's
// replay buffer on demand for pane_read, wait_output, and worker exit reports
// when no GUI window is attached. Pure QtCore + libghostty-vt (no QtGui).
namespace headlessvt {

struct RecentRead {
    QString text;
    QString cursor;
    bool truncated = false;
};

struct CommandRecord {
    QString command;
    int exitCode = 0;
    QString output;
};

// Bottom 12 non-blank viewport rows (or fewer if `lines > 0`), matching
// TerminalView::readVisible.
QString readVisible(const QByteArray& replay, int cols, int rows, int lines = 0);

// readVisible for a session whose screen is read again and again (on each key
// at an agent's prompt): keeps the terminal and feeds it only what was printed
// since the last read. A new size draws the whole replay again, as readVisible
// does, and so does output the replay no longer holds all of.
class ScreenTracker {
public:
    ScreenTracker();
    ~ScreenTracker();
    // `totalBytes`: all the session has printed, whose end `replay` holds.
    QString readVisible(const ReplayBuffer& replay, quint64 totalBytes, int cols, int rows);
    // Frees the terminal; the next read starts over.
    void reset();
    bool active() const { return m_term != nullptr; }
    // Bytes fed to a terminal so far, for tests.
    quint64 bytesFed() const { return m_bytesFed; }

private:
    struct Term;
    std::unique_ptr<Term> m_term;
    int m_cols = 0;
    int m_rows = 0;
    quint64 m_at = 0;  // the session's output the terminal has seen
    quint64 m_bytesFed = 0;
};

// Scrollback + screen or incremental transcript since cursor, matching
// TerminalView::readRecent.
RecentRead readRecent(const QByteArray& replay, quint64 totalBytes, const QString& generation, int cols, int rows,
                      int lines = 0, const QString& since = {});

// OSC 133 C/D command records parsed from the replay buffer.
QList<CommandRecord> commandRecords(const QByteArray& replay, int lines = 0);

// True when `match` appears in the replay transcript or rendered visible screen.
bool outputContains(const QByteArray& replay, int cols, int rows, const QString& match);

// Follows DECSET/DECRST 2004 (bracketed paste) in a session's output, a
// chunk at a time, so pane_run can paste the way the program asked for even
// after the sequence has scrolled out of the replay buffer.
class BracketedPasteTracker {
public:
    void feed(const QByteArray& chunk);
    bool enabled() const { return m_enabled; }

private:
    bool m_enabled = false;
    QByteArray m_carry;
};

// `text` as a terminal paste: wrapped in ESC[200~ … ESC[201~ when
// `bracketed`, with what would end the paste early taken out (libghostty-vt's
// paste encoding, as TerminalCore::encodePaste).
QByteArray encodePaste(const QString& text, bool bracketed);

} // namespace headlessvt
} // namespace cortlandd
