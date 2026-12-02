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

} // namespace headlessvt
} // namespace cortlandd
