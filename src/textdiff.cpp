#include "textdiff.h"

#include <QStringList>
#include <algorithm>
#include <vector>

namespace textdiff {
namespace {

QStringList splitLines(const QString& s) {
    if (s.isEmpty()) return {};
    QStringList lines = s.split('\n');
    if (lines.last().isEmpty()) lines.removeLast();  // a trailing newline isn't a line
    return lines;
}

struct Op {
    Line::Kind kind;
    int a;  // index into old, or -1
    int b;  // index into new, or -1
};

// Edit script between a and b. Common prefix and suffix are peeled off first,
// so the quadratic table covers only the changed middle, which for an agent's
// edit is usually small.
std::vector<Op> script(const QStringList& a, const QStringList& b, bool& tooBig) {
    int start = 0;
    while (start < a.size() && start < b.size() && a[start] == b[start]) ++start;
    int endA = int(a.size()), endB = int(b.size());
    while (endA > start && endB > start && a[endA - 1] == b[endB - 1]) { --endA; --endB; }
    const int n = endA - start, m = endB - start;
    tooBig = qint64(n) * qint64(m) > 25'000'000;  // about 100 MB of table

    std::vector<Op> ops;
    for (int i = 0; i < start; ++i) ops.push_back({Line::Context, i, i});
    if (tooBig) {
        for (int i = start; i < endA; ++i) ops.push_back({Line::Removed, i, -1});
        for (int j = start; j < endB; ++j) ops.push_back({Line::Added, -1, j});
    } else {
        // lcs[i][j] = LCS length of a[start+i..endA) and b[start+j..endB)
        std::vector<int> lcs(size_t(n + 1) * size_t(m + 1), 0);
        auto at = [&](int i, int j) -> int& { return lcs[size_t(i) * size_t(m + 1) + size_t(j)]; };
        for (int i = n - 1; i >= 0; --i)
            for (int j = m - 1; j >= 0; --j)
                at(i, j) = a[start + i] == b[start + j] ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));
        int i = 0, j = 0;
        while (i < n || j < m) {
            if (i < n && j < m && a[start + i] == b[start + j]) {
                ops.push_back({Line::Context, start + i, start + j});
                ++i;
                ++j;
            } else if (j < m && (i == n || at(i, j + 1) >= at(i + 1, j))) {
                ops.push_back({Line::Added, -1, start + j});
                ++j;
            } else {
                ops.push_back({Line::Removed, start + i, -1});
                ++i;
            }
        }
    }
    for (int i = endA, j = endB; i < a.size(); ++i, ++j) ops.push_back({Line::Context, i, j});
    // Within each run of changes, removals come before additions, the
    // familiar order.
    for (size_t k = 0; k < ops.size();) {
        if (ops[k].kind == Line::Context) { ++k; continue; }
        size_t e = k;
        while (e < ops.size() && ops[e].kind != Line::Context) ++e;
        std::stable_partition(ops.begin() + long(k), ops.begin() + long(e),
                              [](const Op& o) { return o.kind == Line::Removed; });
        k = e;
    }
    return ops;
}

} // namespace

Result diff(const QString& before, const QString& after, int context) {
    const QStringList a = splitLines(before), b = splitLines(after);
    Result r;
    const std::vector<Op> ops = script(a, b, r.truncated);
    // Which ops to show: every change, plus `context` unchanged lines on each
    // side of it.
    std::vector<bool> show(ops.size(), false);
    for (size_t k = 0; k < ops.size(); ++k) {
        if (ops[k].kind == Line::Context) continue;
        const size_t from = k >= size_t(context) ? k - size_t(context) : 0;
        const size_t to = std::min(ops.size() - 1, k + size_t(context));
        for (size_t x = from; x <= to; ++x) show[x] = true;
    }
    int lastShown = -2;
    for (size_t k = 0; k < ops.size(); ++k) {
        if (!show[k]) continue;
        const Op& op = ops[k];
        if (int(k) != lastShown + 1) {
            // A hunk header: where this stretch starts in each file.
            int oldStart = 0, newStart = 0;
            for (size_t x = k; x < ops.size(); ++x) {
                if (!oldStart && ops[x].a >= 0) oldStart = ops[x].a + 1;
                if (!newStart && ops[x].b >= 0) newStart = ops[x].b + 1;
                if (oldStart && newStart) break;
            }
            r.lines.push_back({Line::Hunk, QStringLiteral("@@ -%1 +%2 @@").arg(oldStart).arg(newStart), 0, 0});
        }
        lastShown = int(k);
        Line line{op.kind, op.a >= 0 ? a[op.a] : b[op.b], op.a + 1, op.b + 1};
        if (op.kind == Line::Added) ++r.added;
        if (op.kind == Line::Removed) ++r.removed;
        r.lines.push_back(line);
    }
    return r;
}

} // namespace textdiff
