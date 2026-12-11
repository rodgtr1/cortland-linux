#include "panelayout.h"

#include "panenames.h"

#include <QUuid>
#include <cmath>

namespace {

bool isLeaf(const QVariantMap& n) { return n.contains("pane"); }

QVariantList evenSizes(int n) {
    QVariantList s;
    for (int i = 0; i < n; ++i) s << 1.0 / n;
    return s;
}

QVariantList normalized(QVariantList sizes, int n) {
    if (sizes.size() != n) return evenSizes(n);
    qreal total = 0;
    for (const QVariant& v : sizes) total += std::max(0.0, v.toDouble());
    if (total <= 0) return evenSizes(n);
    for (QVariant& v : sizes) v = std::max(0.0, v.toDouble()) / total;
    return sizes;
}

QVariantMap splitIn(const QVariantMap& node, const QString& paneId, const QString& dir, const QString& newId,
                    bool& done) {
    if (isLeaf(node)) {
        if (node.value("pane").toString() != paneId) return node;
        done = true;
        return QVariantMap{{"split", dir},
                           {"children", QVariantList{node, PaneLayout::leaf(newId)}},
                           {"sizes", evenSizes(2)}};
    }
    QVariantList children = node.value("children").toList();
    for (int i = 0; i < children.size(); ++i) {
        const QVariantMap child = children[i].toMap();
        // Splitting a direct child in this split's own direction adds a
        // sibling instead of nesting, and evens the sizes.
        if (isLeaf(child) && child.value("pane").toString() == paneId && node.value("split").toString() == dir) {
            children.insert(i + 1, PaneLayout::leaf(newId));
            done = true;
            QVariantMap out = node;
            out["children"] = children;
            out["sizes"] = evenSizes(int(children.size()));
            return out;
        }
        const QVariantMap replaced = splitIn(child, paneId, dir, newId, done);
        if (done) {
            children[i] = replaced;
            QVariantMap out = node;
            out["children"] = children;
            return out;
        }
    }
    return node;
}

QVariantMap removeIn(const QVariantMap& node, const QString& paneId) {
    if (isLeaf(node)) return node.value("pane").toString() == paneId ? QVariantMap() : node;
    QVariantList children = node.value("children").toList();
    QVariantList sizes = normalized(node.value("sizes").toList(), int(children.size()));
    QVariantList keptChildren, keptSizes;
    for (int i = 0; i < children.size(); ++i) {
        const QVariantMap c = removeIn(children[i].toMap(), paneId);
        if (c.isEmpty()) continue;
        keptChildren << c;
        keptSizes << sizes[i];
    }
    if (keptChildren.isEmpty()) return {};
    if (keptChildren.size() == 1) return keptChildren.first().toMap();
    QVariantMap out = node;
    out["children"] = keptChildren;
    out["sizes"] = normalized(keptSizes, int(keptChildren.size()));
    return out;
}

void collect(const QVariantMap& node, QStringList& out) {
    if (isLeaf(node)) {
        out << node.value("pane").toString();
        return;
    }
    for (const QVariant& c : node.value("children").toList()) collect(c.toMap(), out);
}

// Lays out `node` in `r`, calling `onPane` for leaves and `onDivider` for the
// boundary after each non-last child.
template <typename P, typename D>
void layout(const QVariantMap& node, QRectF r, qreal gap, QVariantList path, P onPane, D onDivider) {
    if (isLeaf(node)) {
        onPane(node.value("pane").toString(), r);
        return;
    }
    const bool row = node.value("split").toString() == "row";
    const QVariantList children = node.value("children").toList();
    const QVariantList sizes = normalized(node.value("sizes").toList(), int(children.size()));
    const int n = int(children.size());
    const qreal extent = (row ? r.width() : r.height()) - gap * (n - 1);
    qreal pos = row ? r.left() : r.top();
    for (int i = 0; i < n; ++i) {
        // Whole pixels, with the last child taking the remainder, so panes
        // never overlap or leave a hairline.
        const qreal end = i == n - 1 ? (row ? r.right() : r.bottom())
                                     : std::round(pos + extent * sizes[i].toDouble());
        const QRectF child = row ? QRectF(pos, r.top(), end - pos, r.height())
                                 : QRectF(r.left(), pos, r.width(), end - pos);
        QVariantList childPath = path;
        childPath << i;
        layout(children[i].toMap(), child, gap, childPath, onPane, onDivider);
        if (i < n - 1) {
            const QRectF div = row ? QRectF(end, r.top(), gap, r.height()) : QRectF(r.left(), end, r.width(), gap);
            onDivider(div, path, i, row, r);
        }
        pos = end + gap;
    }
}

QVariantMap rectMap(const QRectF& r) {
    return {{"x", r.x()}, {"y", r.y()}, {"width", r.width()}, {"height", r.height()}};
}

QVariantMap resizeAt(const QVariantMap& node, const QVariantList& path, int depth, int index, qreal fraction) {
    if (isLeaf(node)) return node;
    QVariantMap out = node;
    QVariantList children = node.value("children").toList();
    if (depth < path.size()) {
        const int i = path[depth].toInt();
        if (i < 0 || i >= children.size()) return node;
        children[i] = resizeAt(children[i].toMap(), path, depth + 1, index, fraction);
        out["children"] = children;
        return out;
    }
    QVariantList sizes = normalized(node.value("sizes").toList(), int(children.size()));
    if (index < 0 || index + 1 >= sizes.size()) return node;
    // Only the two children around the boundary change size; everything
    // before `index` keeps its share.
    qreal before = 0;
    for (int i = 0; i < index; ++i) before += sizes[i].toDouble();
    const qreal pair = sizes[index].toDouble() + sizes[index + 1].toDouble();
    if (!std::isfinite(fraction) || !std::isfinite(pair) || pair <= 0) return node;
    // Each keeps at least 8% of the whole, or half the pair when the pair is
    // smaller than 16%, so the bounds never cross (std::clamp requires lo <= hi).
    const qreal minShare = std::min<qreal>(0.08, pair / 2);
    const qreal first = std::clamp(fraction - before, minShare, pair - minShare);
    sizes[index] = first;
    sizes[index + 1] = pair - first;
    out["sizes"] = sizes;
    return out;
}

} // namespace

QVariantMap PaneLayout::leaf(const QString& paneId) { return QVariantMap{{"pane", paneId}}; }

QString PaneLayout::newId() { return QUuid::createUuid().toString(QUuid::WithoutBraces).toLower(); }

QString PaneLayout::newPaneId(const QStringList& taken) { return panenames::newPaneId(taken); }

QVariantMap PaneLayout::split(const QVariantMap& tree, const QString& paneId, const QString& direction,
                              const QString& newId) {
    if (!canSplit(tree)) return tree;
    const QString dir = direction == "column" ? "column" : "row";
    bool done = false;
    return splitIn(tree, paneId, dir, newId, done);
}

bool PaneLayout::canSplitIn(const QVariantMap& tree, const QString& paneId, const QString& direction, qreal width,
                            qreal height, qreal gap) {
    if (!canSplit(tree) || !panes(tree).contains(paneId)) return false;
    if (width <= 0 || height <= 0) return true;
    const QString sentinel = QStringLiteral("__probe__");
    const QVariantMap next = split(tree, paneId, direction, sentinel);
    const QVariantMap all = rects(next, width, height, gap);
    const QVariantMap a = all.value(paneId).toMap();
    const QVariantMap b = all.value(sentinel).toMap();
    if (a.isEmpty() || b.isEmpty()) return false;
    const bool row = direction != QLatin1String("column");
    if (row) return a.value("width").toDouble() >= kMinPaneWidth && b.value("width").toDouble() >= kMinPaneWidth;
    return a.value("height").toDouble() >= kMinPaneHeight && b.value("height").toDouble() >= kMinPaneHeight;
}

QVariantMap PaneLayout::remove(const QVariantMap& tree, const QString& paneId) { return removeIn(tree, paneId); }

QStringList PaneLayout::panes(const QVariantMap& tree) {
    QStringList out;
    if (!tree.isEmpty()) collect(tree, out);
    return out;
}

QVariantMap PaneLayout::rects(const QVariantMap& tree, qreal width, qreal height, qreal gap) {
    QVariantMap out;
    if (tree.isEmpty()) return out;
    layout(tree, QRectF(0, 0, width, height), gap, {},
           [&](const QString& id, QRectF r) { out.insert(id, rectMap(r)); },
           [](QRectF, const QVariantList&, int, bool, QRectF) {});
    return out;
}

QVariantList PaneLayout::dividers(const QVariantMap& tree, qreal width, qreal height, qreal gap) {
    QVariantList out;
    if (tree.isEmpty()) return out;
    layout(tree, QRectF(0, 0, width, height), gap, {}, [](const QString&, QRectF) {},
           [&](QRectF r, const QVariantList& path, int index, bool row, QRectF parent) {
               QVariantMap d = rectMap(r);
               d["path"] = path;
               d["index"] = index;
               d["vertical"] = row;  // a row split has vertical dividers
               d["parentStart"] = row ? parent.left() : parent.top();
               d["parentExtent"] = row ? parent.width() : parent.height();
               out << d;
           });
    return out;
}

QVariantMap PaneLayout::resize(const QVariantMap& tree, const QVariantList& path, int index, qreal fraction) {
    return resizeAt(tree, path, 0, index, fraction);
}

QString PaneLayout::neighbor(const QVariantMap& tree, const QString& paneId, const QString& direction) {
    const QVariantMap all = rects(tree, 1000, 1000, 0);
    if (!all.contains(paneId)) return {};
    const QVariantMap m = all.value(paneId).toMap();
    const QRectF from(m["x"].toDouble(), m["y"].toDouble(), m["width"].toDouble(), m["height"].toDouble());
    QString best;
    qreal bestScore = 1e9;
    for (auto it = all.constBegin(); it != all.constEnd(); ++it) {
        if (it.key() == paneId) continue;
        const QVariantMap o = it.value().toMap();
        const QRectF r(o["x"].toDouble(), o["y"].toDouble(), o["width"].toDouble(), o["height"].toDouble());
        qreal distance = -1, overlap = 0;
        if (direction == "left" && r.right() <= from.left() + 0.5) {
            distance = from.left() - r.right();
            overlap = std::min(r.bottom(), from.bottom()) - std::max(r.top(), from.top());
        } else if (direction == "right" && r.left() >= from.right() - 0.5) {
            distance = r.left() - from.right();
            overlap = std::min(r.bottom(), from.bottom()) - std::max(r.top(), from.top());
        } else if (direction == "up" && r.bottom() <= from.top() + 0.5) {
            distance = from.top() - r.bottom();
            overlap = std::min(r.right(), from.right()) - std::max(r.left(), from.left());
        } else if (direction == "down" && r.top() >= from.bottom() - 0.5) {
            distance = r.top() - from.bottom();
            overlap = std::min(r.right(), from.right()) - std::max(r.left(), from.left());
        }
        if (distance < 0 || overlap <= 0) continue;
        const qreal score = distance * 10 - overlap;
        if (score < bestScore) {
            bestScore = score;
            best = it.key();
        }
    }
    return best;
}

QString PaneLayout::cycle(const QVariantMap& tree, const QString& paneId, int step) {
    const QStringList all = panes(tree);
    if (all.isEmpty()) return {};
    const int i = int(all.indexOf(paneId));
    if (i < 0) return all.first();
    const int n = int(all.size());
    return all[((i + step) % n + n) % n];
}

bool PaneLayout::valid(const QVariantMap& tree) {
    if (tree.isEmpty()) return false;
    if (isLeaf(tree)) return !tree.value("pane").toString().isEmpty();
    const QString dir = tree.value("split").toString();
    if (dir != "row" && dir != "column") return false;
    const QVariantList children = tree.value("children").toList();
    if (children.size() < 2) return false;
    for (const QVariant& c : children)
        if (!valid(c.toMap())) return false;
    QStringList ids = panes(tree);
    return ids.size() <= kMaxPanes && ids.removeDuplicates() == 0;
}

QStringList PaneLayout::closingWith(const QString& paneId, const QVariantList& panes) {
    QStringList out;
    if (paneId.isEmpty()) return out;
    for (const QVariant& v : panes) {
        const QVariantMap p = v.toMap();
        if (p.value("kind").toString() == QLatin1String("changes") && p.value("followed").toString() == paneId &&
            p.value("comments").toInt() == 0)
            out << p.value("id").toString();
    }
    return out;
}
