#pragma once

#include <QObject>
#include <QRectF>
#include <QVariantList>
#include <QVariantMap>

// The split layout of one tab, as a tree of plain maps so QML can hold it and
// the session file can store it:
//
//   {"pane": "pane-3"}
//   {"split": "row" | "column", "children": [node, ...], "sizes": [0.5, 0.5]}
//
// "row" places children side by side, "column" stacks them. Splitting a pane
// in its parent's direction adds a sibling and evens the sizes, as the Mac
// app does; splitting across it nests a new split. All functions are pure.
class PaneLayout : public QObject {
    Q_OBJECT
public:
    static constexpr int kMaxPanes = 16;
    static constexpr qreal kMinPaneWidth = 120.0;
    static constexpr qreal kMinPaneHeight = 60.0;

    using QObject::QObject;

    Q_INVOKABLE static QVariantMap leaf(const QString& paneId);
    // A new pane or tab id: a lowercase UUID, as the control socket expects.
    Q_INVOKABLE static QString newId();
    // A new pane id whose short id (last 3 characters, all digits) no id in
    // `taken` shares; see panenames::newPaneId.
    Q_INVOKABLE static QString newPaneId(const QStringList& taken);
    // Splits `paneId` and places `newId` after it ("row" = to the right,
    // "column" = below). Returns the tree unchanged when the tab is full.
    Q_INVOKABLE static QVariantMap split(const QVariantMap& tree, const QString& paneId,
                                         const QString& direction, const QString& newId);
    // Removes a pane, collapsing splits left with one child. An empty map
    // means the tab has no panes left.
    Q_INVOKABLE static QVariantMap remove(const QVariantMap& tree, const QString& paneId);
    Q_INVOKABLE static QStringList panes(const QVariantMap& tree);
    Q_INVOKABLE static int count(const QVariantMap& tree) { return int(panes(tree).size()); }
    Q_INVOKABLE static bool canSplit(const QVariantMap& tree) { return count(tree) < kMaxPanes; }
    // True when splitting `paneId` in `direction` stays within kMaxPanes and
    // leaves every resulting pane at least kMinPaneWidth x kMinPaneHeight when
    // `width` and `height` are positive.
    Q_INVOKABLE static bool canSplitIn(const QVariantMap& tree, const QString& paneId, const QString& direction,
                                       qreal width, qreal height, qreal gap);

    // Pane rectangles within `bounds`, with `gap` pixels between panes:
    // {"pane-1": {x, y, width, height}, ...}
    Q_INVOKABLE static QVariantMap rects(const QVariantMap& tree, qreal width, qreal height, qreal gap);
    // Draggable dividers: [{x, y, width, height, path, index, vertical}, ...]
    // where path/index name the split and the boundary after child `index`.
    Q_INVOKABLE static QVariantList dividers(const QVariantMap& tree, qreal width, qreal height, qreal gap);
    // Moves the boundary after child `index` of the split at `path` (a list of
    // child indexes from the root) to `fraction` of that split's extent.
    Q_INVOKABLE static QVariantMap resize(const QVariantMap& tree, const QVariantList& path, int index,
                                          qreal fraction);
    // The neighbor of `paneId` in a direction ("left", "right", "up", "down"),
    // by geometry; empty when there is none.
    Q_INVOKABLE static QString neighbor(const QVariantMap& tree, const QString& paneId, const QString& direction);
    // Next or previous pane in reading order, wrapping.
    Q_INVOKABLE static QString cycle(const QVariantMap& tree, const QString& paneId, int step);
    // True when the tree is well formed (used to validate restored sessions).
    Q_INVOKABLE static bool valid(const QVariantMap& tree);

    // The changes panes that go with pane `paneId` when Cortland closes it
    // with its tab (a queue item's run ending, task close or done): those
    // following its turns, opened beside it when a turn ended, that hold no
    // unsent review comments. So a worker and its turn's diff leave an
    // emptied tab, which closes, instead of a changes pane bound to a
    // worktree about to be removed. A changes pane the person opened (it
    // follows no one) always stays. `panes` is the tab's, as
    // [{id, kind: "terminal" | "changes" | "editor" | "queue", followed, comments}].
    Q_INVOKABLE static QStringList closingWith(const QString& paneId, const QVariantList& panes);
};
