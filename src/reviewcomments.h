#pragma once

#include "gitdiff.h"

#include <QList>
#include <QString>
#include <optional>

// Review comments in the changes pane: notes the user attaches to diff lines
// and sends to an agent as one prompt. Ported from the Mac app's
// ChangesComments; plain values and pure functions, so every decision is
// testable without a window. Rows are gitdiff::rows() of one file's patch.
namespace reviewcomments {

// One quoted diff line.
struct Line {
    gitdiff::Row::Kind kind = gitdiff::Row::Context;  // Context, Added, or Removed
    int number = 0;  // new-file line number; 0 for a removed line
    QString text;
    bool operator==(const Line&) const = default;
};

// The new-file line numbers a comment points at.
struct Location {
    int first = 0;
    int last = 0;
    bool operator==(const Location&) const = default;
};

// A [first, end) span of row indices.
struct RowRange {
    int first = 0;
    int end = 0;
    bool operator==(const RowRange&) const = default;
};

enum class Anchor {
    Attached,  // `rows` are the commented rows of the file's current diff
    Pending,   // the section was rebuilt and its rows are not known yet
    Detached,  // the quoted code is no longer in the diff exactly once
};

struct Comment {
    QString id;
    QString path;  // relative to the repository root
    QString text;
    QList<Line> lines;  // hunk headers and separators left out
    std::optional<Location> location;
    Anchor anchor = Anchor::Attached;
    RowRange rows;
};

struct Agent {
    QString id;
    QString label;
    bool operator==(const Agent&) const = default;
};

// What the review bar's primary button does: copy with no agent, send to
// the only one, or offer a menu of several.
struct SendMode {
    enum Kind { Copy, Send, Choose };
    Kind kind = Copy;
    QList<Agent> agents;
    static SendMode forAgents(const QList<Agent>& agents);
};

// A pane the window knows about, as the candidate filter sees it.
struct AgentPane {
    QString id;
    QString label;
    QString directory;  // empty when unknown
    bool runsAgent = false;
    // The linked worktree the pane is in, empty when it isn't in one: a
    // worktree kept inside its repository's folder isn't part of that checkout.
    QString worktree = {};
};

constexpr int kMaxQuotedLines = 8;
inline const QString kDetachedNote = QStringLiteral("(This code has changed since the comment was written.)");

// `first..last` (inclusive) trimmed to its first and last diff line; nullopt
// when it touches none (only hunk headers or separators) or is out of range.
std::optional<RowRange> lineRange(const QList<gitdiff::Row>& rows, int first, int last);
QList<Line> lines(const QList<gitdiff::Row>& rows, RowRange range);
// The new-file numbers of the commented rows. Rows without one (removed
// lines) borrow the nearest following numbered row, then the nearest
// preceding one; nullopt when the diff has none.
std::optional<Location> location(const QList<gitdiff::Row>& rows, RowRange range);
// Where `lines` sit in a new diff: the one place that exact sequence (kinds
// and text) appears, skipping non-line rows; nullopt for none or several.
std::optional<RowRange> reanchor(const QList<Line>& lines, const QList<gitdiff::Row>& rows);
// Re-anchors a comment against a rebuilt diff (Attached or Detached; a
// refresh never deletes a comment).
void reanchor(Comment& comment, const QList<gitdiff::Row>& rows);

// `directory` is `root` or inside it; a sibling sharing a name prefix is not.
bool isWithin(const QString& directory, const QString& root);
// Panes running an agent whose working directory is in the repository.
QList<Agent> candidates(const QList<AgentPane>& panes, const QString& repositoryPath);

QString countText(int count);  // "1 comment", "3 comments"
// The prompt sent to the agent: `intro` (changes::Source::commentIntro), then
// the comments ordered by path, then line, each with up to eight quoted lines.
QString message(const QList<Comment>& comments, const QString& intro);

} // namespace reviewcomments
