#pragma once

#include <QString>
#include <QVector>

// A line diff for review cards: unified hunks with context, from a
// longest-common-subsequence match over lines.
namespace textdiff {

struct Line {
    enum Kind { Context, Added, Removed, Hunk } kind;
    QString text;
    int oldLine = 0;  // 1-based; 0 when not applicable
    int newLine = 0;
};

struct Result {
    QVector<Line> lines;
    int added = 0;
    int removed = 0;
    bool truncated = false;  // too large to diff line by line; shown as a summary
};

// `context` lines of unchanged text around each change. Inputs past a few
// thousand lines on both sides fall back to a whole-file replacement view.
Result diff(const QString& before, const QString& after, int context = 3);

} // namespace textdiff
