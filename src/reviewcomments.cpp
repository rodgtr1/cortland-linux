#include "reviewcomments.h"

#include <QDir>
#include <algorithm>
#include <climits>

namespace reviewcomments {

SendMode SendMode::forAgents(const QList<Agent>& agents) {
    if (agents.isEmpty()) return {Copy, {}};
    if (agents.size() == 1) return {Send, agents};
    return {Choose, agents};
}

std::optional<RowRange> lineRange(const QList<gitdiff::Row>& rows, int first, int last) {
    if (rows.isEmpty()) return std::nullopt;
    first = std::max(0, first);
    last = std::min(int(rows.size()) - 1, last);
    int a = -1, b = -1;
    for (int i = first; i <= last; ++i) {
        if (!rows[i].isLine()) continue;
        if (a < 0) a = i;
        b = i;
    }
    if (a < 0) return std::nullopt;
    return RowRange{a, b + 1};
}

QList<Line> lines(const QList<gitdiff::Row>& rows, RowRange range) {
    QList<Line> out;
    for (int i = std::max(0, range.first); i < std::min(range.end, int(rows.size())); ++i)
        if (rows[i].isLine()) out << Line{rows[i].kind, rows[i].number, rows[i].text};
    return out;
}

std::optional<Location> location(const QList<gitdiff::Row>& rows, RowRange range) {
    const int first = std::max(0, range.first), end = std::min(range.end, int(rows.size()));
    int a = 0, b = 0;
    for (int i = first; i < end; ++i) {
        if (!rows[i].isLine() || rows[i].number == 0) continue;
        if (a == 0) a = rows[i].number;
        b = rows[i].number;
    }
    if (a) return Location{a, b};
    for (int i = end; i < rows.size(); ++i)
        if (rows[i].isLine() && rows[i].number) return Location{rows[i].number, rows[i].number};
    for (int i = first - 1; i >= 0; --i)
        if (rows[i].isLine() && rows[i].number) return Location{rows[i].number, rows[i].number};
    return std::nullopt;
}

std::optional<RowRange> reanchor(const QList<Line>& quoted, const QList<gitdiff::Row>& rows) {
    if (quoted.isEmpty()) return std::nullopt;
    QList<int> lineRows;
    for (int i = 0; i < rows.size(); ++i)
        if (rows[i].isLine()) lineRows << i;
    if (lineRows.size() < quoted.size()) return std::nullopt;
    std::optional<RowRange> match;
    for (int start = 0; start + quoted.size() <= lineRows.size(); ++start) {
        bool same = true;
        for (int k = 0; k < quoted.size() && same; ++k) {
            const gitdiff::Row& r = rows[lineRows[start + k]];
            same = r.kind == quoted[k].kind && r.text == quoted[k].text;
        }
        if (!same) continue;
        if (match) return std::nullopt;  // twice: no single place to put it
        match = RowRange{lineRows[start], lineRows[start + quoted.size() - 1] + 1};
    }
    return match;
}

void reanchor(Comment& comment, const QList<gitdiff::Row>& rows) {
    if (auto moved = reanchor(comment.lines, rows)) {
        comment.rows = *moved;
        comment.anchor = Anchor::Attached;
        comment.location = location(rows, *moved);
    } else {
        comment.anchor = Anchor::Detached;
    }
}

bool isWithin(const QString& directory, const QString& root) {
    const QString d = QDir::cleanPath(directory);
    const QString r = QDir::cleanPath(root);
    if (d == r) return true;
    return d.startsWith(r.endsWith('/') ? r : r + '/');
}

QList<Agent> candidates(const QList<AgentPane>& panes, const QString& repositoryPath) {
    QList<Agent> out;
    for (const AgentPane& p : panes) {
        if (!p.runsAgent || p.directory.isEmpty() || !isWithin(p.directory, repositoryPath)) continue;
        if (!p.worktree.isEmpty() && !isWithin(repositoryPath, p.worktree)) continue;
        out << Agent{p.id, p.label};
    }
    return out;
}

QString countText(int count) { return count == 1 ? QStringLiteral("1 comment") : QStringLiteral("%1 comments").arg(count); }

namespace {

QString locationText(const Comment& c) {
    if (!c.location) return c.path;
    if (c.location->first == c.location->last) return QStringLiteral("%1:%2").arg(c.path).arg(c.location->first);
    return QStringLiteral("%1:%2-%3").arg(c.path).arg(c.location->first).arg(c.location->last);
}

QString marker(gitdiff::Row::Kind kind) {
    switch (kind) {
    case gitdiff::Row::Removed: return QStringLiteral("-");
    case gitdiff::Row::Added: return QStringLiteral("+");
    default: return QStringLiteral(" ");
    }
}

} // namespace

QString message(const QList<Comment>& comments, const QString& intro) {
    QList<int> order;
    for (int i = 0; i < comments.size(); ++i) order << i;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        const Comment& x = comments[a];
        const Comment& y = comments[b];
        if (x.path != y.path) return x.path < y.path;
        const int lx = x.location ? x.location->first : INT_MAX;
        const int ly = y.location ? y.location->first : INT_MAX;
        return lx < ly;
    });

    QStringList items{intro};
    for (int n = 0; n < order.size(); ++n) {
        const Comment& c = comments[order[n]];
        QStringList item{QStringLiteral("%1. %2").arg(n + 1).arg(locationText(c))};
        for (int k = 0; k < std::min(int(c.lines.size()), kMaxQuotedLines); ++k)
            item << QStringLiteral("   > ") + marker(c.lines[k].kind) + c.lines[k].text;
        if (c.lines.size() > kMaxQuotedLines)
            item << QStringLiteral("   > ... (%1 more lines)").arg(c.lines.size() - kMaxQuotedLines);
        if (c.anchor == Anchor::Detached) item << QStringLiteral("   ") + kDetachedNote;
        for (const QString& textLine : c.text.split('\n')) item << QStringLiteral("   ") + textLine;
        items << item.join('\n');
    }
    return items.join(QStringLiteral("\n\n"));
}

} // namespace reviewcomments
