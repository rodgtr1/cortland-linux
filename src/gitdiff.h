#pragma once

#include <QList>
#include <QSet>
#include <QString>
#include <optional>

// Unified diff parsing for the changes pane, ported from the parsing half of
// the Mac app's InlineDiffRenderer plus the section rules of its changes
// pane. Pure functions over text, safe on any thread.
namespace gitdiff {

struct Line {
    enum Kind { Context, Added, Removed };
    Kind kind = Context;
    int oldNumber = 0;  // 0 for an added line
    int newNumber = 0;  // 0 for a removed line
    QString text;       // without the +/-/space prefix
    bool noNewlineAtEnd = false;  // followed by "\ No newline at end of file"
};

struct Hunk {
    int oldStart = 0, oldCount = 0, newStart = 0, newCount = 0;
    // git's enclosing function or section text after the closing @@; "" for none.
    QString section;
    QList<Line> lines;
};

struct FileDiff {
    enum Change { Modified, Added, Deleted, Renamed, Copied };
    Change change = Modified;
    QString path;     // the new path, or the old one for a deleted file
    QString oldPath;  // without a/; empty for an added file
    QString newPath;  // without b/; empty for a deleted file
    QString oldMode, newMode;  // e.g. "100644", "100755"; empty when not stated
    int similarity = -1;       // rename/copy similarity percent; -1 when not stated
    bool isBinary = false;
    // The synthetic conflict view (GitService's "conflict" metadata line):
    // context lines carry conflict markers and sides.
    bool isConflict = false;
    // A combined diff (`diff --cc`) of an unmerged path; its hunks are not parsed.
    bool isCombined = false;
    QList<Hunk> hunks;
    int added = 0;
    int removed = 0;

    bool modeChanged() const { return !oldMode.isEmpty() && !newMode.isEmpty() && oldMode != newMode; }
};

struct Totals {
    int files = 0;
    int added = 0;
    int removed = 0;
};

QList<FileDiff> parse(const QString& unifiedDiff);
Totals totals(const QList<FileDiff>& files);

// Added and removed lines inside hunks; the ---/+++ header lines sit before
// the first @@, so they are never counted.
struct Counts {
    int added = 0;
    int removed = 0;
    bool operator==(const Counts&) const = default;
};
Counts changeCounts(const QString& diff);

// MARK: - Rows: what the changes pane draws, one per visual line

struct Row {
    enum Kind {
        HunkHeader,  // git's section text for a hunk, unnumbered
        Separator,   // "⋯" between hunks that have no section text
        Context,
        Added,
        Removed,
    };
    // For a line of a conflicted file's synthetic view.
    enum ConflictPart { NotConflict, Marker, Ours, Base, Theirs };

    Kind kind = Context;
    // New-file line number for context and added lines, 0 for removed lines
    // and the unnumbered rows; this is the number a comment quotes.
    int number = 0;
    int oldNumber = 0;  // old-file line number for context and removed lines
    QString text;
    ConflictPart conflict = NotConflict;
    // The changed characters (UTF-16 offsets into `text`) of a removed line
    // paired with an added one, or the reverse; -1 when nothing is emphasized.
    int emphasisStart = -1;
    int emphasisLength = 0;

    bool isLine() const { return kind == Context || kind == Added || kind == Removed; }
    bool isChange() const { return kind == Added || kind == Removed; }
};

struct Rows {
    QList<Row> rows;  // the first `limit` rows when a limit was given
    int total = 0;    // every row the whole diff has
};

// The Mac renderer's row walk: file metadata hidden, a header row for each
// hunk with section text, a separator between later hunks without it,
// removed lines directly above their replacements. Rows past `limit` are
// counted, never built. An empty result is the "No changes" placeholder.
Rows rows(const QString& diff, int limit = -1);

// Each maximal run of added or removed rows, as [first, end) row indices.
QList<std::pair<int, int>> changeBlocks(const QList<Row>& rows);

// The common-prefix/suffix character difference of a removed and an added
// line, as (start, length) pairs in UTF-16 units. nullopt sides when that
// side has nothing to emphasize or the lines are too different (more than
// 70% changed) for emphasis to mean anything.
struct Intraline {
    std::optional<std::pair<int, int>> oldRange;
    std::optional<std::pair<int, int>> newRange;
};
Intraline intralineDifference(const QString& oldLine, const QString& newLine);

// MARK: - Section rules

// A diff with more rendered rows than this renders only this many until the
// user asks for the rest ("Show N more lines").
constexpr int kMaxRenderedDiffLines = 5000;
// A diff with more changed lines (added plus removed) than this starts collapsed.
constexpr int kLargeDiffLineCount = 500;

struct RenderedLines {
    int rendered = 0;
    int remaining = 0;  // what the "Show N more lines" row offers; 0 for no row
};
RenderedLines renderedDiffLines(int totalLines, bool fullyShown, int cap = kMaxRenderedDiffLines);

// Generated dependency lockfiles, which start collapsed.
const QSet<QString>& lockfileNames();
bool startsCollapsed(const QString& relativePath, int changedLines);

// The file list's total line, e.g. "7 files, +120 -34".
QString totalText(int fileCount, int added, int removed);

} // namespace gitdiff
