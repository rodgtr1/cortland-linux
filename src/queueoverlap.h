#pragma once

#include "queue.h"

// Overlapping work (docs/queue.md, "Overlapping work"): which open items plan
// or make changes to the same files with no order between them. Advice only:
// the runner never reads it, so nothing here holds an item back, starts one
// or changes its `after`. Pure: what git knows comes in as OverlapFacts.
namespace queue {

// A planned path as it's compared: repository-relative, no "./" or trailing
// "/". A folder covers everything in it. Empty, with `why` ("is absolute, …"),
// for one that can't be used.
QString plannedPath(const QString& raw, QString* why = nullptr);
// Why the item's `paths` can't all be used, naming the first bad one; empty
// when they can. queue add and queue propose refuse it; in an item file
// already there it only makes the item's paths unknown.
QString plannedPathsError(const Item& item);

// What an item that has started changed: its branch since its base, and what's
// uncommitted in its worktree. Not `read`: it couldn't be told (`error`).
struct ItemChanges {
    bool read = false;
    QStringList files;
    QString error;
};
struct OverlapFacts {
    QString defaultBranch;
    QSet<QString> settled;  // accepted and merged, or accepted with nothing left to merge
    QHash<QString, ItemChanges> changes;
};

// Each open item's overlap, by id: {with, unknown?, self_unknown?, summary}.
//   with: [{id, title, state, paths: [{path, this, other ("changed" |
//         "planned")}] (the first kOverlapPaths), more? (how many others),
//         text, advice}]
//   unknown: ids it can't be fully compared with (theirs say self_unknown)
//   self_unknown: why what this item touches isn't fully known
//   summary: one line for when there's nothing in `with` (or beside it); it
//         never says there's no overlap, only what was found and where
// Compared: what items not started plan; what ones in review or accepted
// changed; both for those at work. Two items one of which is after the other
// (directly or through others) aren't compared: that order is yours. Dropped
// and settled items are out, and an item with nothing to compare with has no
// entry.
constexpr int kOverlapPaths = 20;
QHash<QString, QJsonObject> overlaps(const QList<Item>& items, const OverlapFacts& facts);

}  // namespace queue
