#pragma once

#include <QByteArray>
#include <QList>
#include <QString>

namespace cortlandd {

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
