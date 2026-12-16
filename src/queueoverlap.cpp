// Overlapping work (queueoverlap.h; docs/queue.md, "Overlapping work").

#include "queueoverlap.h"

#include <QDir>
#include <QMap>

#include <algorithm>

namespace queue {

namespace {

// Paths named in a line before "and N more".
constexpr int kTextPaths = 3;

bool waitingToStart(const Item& it) { return it.state == State::Draft || it.state == State::Ready; }
bool finishedWork(const Item& it) { return it.state == State::Review || it.state == State::Done; }

// What an item touches: path → whether it's changed (else planned).
struct Touched {
    const Item* item = nullptr;
    QMap<QString, bool> paths;
    QString unknown;  // why this isn't all of it
};

Touched touchedBy(const Item& it, const OverlapFacts& facts) {
    Touched t;
    t.item = &it;
    const ItemChanges changes = waitingToStart(it) ? ItemChanges{} : facts.changes.value(it.id);
    // Review and accepted: what it did says it all, whatever was planned.
    const bool usePlan = !(finishedWork(it) && changes.read);
    QStringList why;
    if (!waitingToStart(it) && !changes.read)
        why << QStringLiteral("its changes couldn't be read%1")
                   .arg(changes.error.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(changes.error));
    if (usePlan) {
        for (const QString& p : it.paths)
            if (const QString path = plannedPath(p); !path.isEmpty()) t.paths.insert(path, false);
        if (const QString bad = plannedPathsError(it); !bad.isEmpty()) why << bad;
        else if (it.paths.isEmpty())
            why << (!changes.read          ? QStringLiteral("no planned paths")
                    : changes.files.isEmpty() ? QStringLiteral("no planned paths, and no changes yet")
                                              : QStringLiteral("no planned paths, so only its changes so far are compared"));
    }
    for (const QString& f : changes.files) t.paths.insert(f, true);
    t.unknown = why.join(QStringLiteral("; "));
    return t;
}

struct Sides {
    bool a = false;  // changed there, not only planned
    bool b = false;
};

// The paths both touch: the same one, or one in a folder the other names
// (then the one inside it).
QMap<QString, Sides> shared(const Touched& a, const Touched& b) {
    QMap<QString, Sides> out;
    auto add = [&out](const QString& path, bool inA, bool inB) {
        Sides& s = out[path];
        s.a = s.a || inA;
        s.b = s.b || inB;
    };
    auto parent = [](const QString& p) { return p.left(qMax<qsizetype>(0, p.lastIndexOf(QLatin1Char('/')))); };
    for (auto i = a.paths.cbegin(); i != a.paths.cend(); ++i)
        for (QString p = i.key(); !p.isEmpty(); p = parent(p))
            if (const auto hit = b.paths.constFind(p); hit != b.paths.cend()) add(i.key(), i.value(), hit.value());
    for (auto i = b.paths.cbegin(); i != b.paths.cend(); ++i)
        for (QString p = parent(i.key()); !p.isEmpty(); p = parent(p))
            if (const auto hit = a.paths.constFind(p); hit != a.paths.cend()) add(i.key(), hit.value(), i.value());
    return out;
}

// What to do about it, from `a`'s side. Both can always run.
QString adviceFor(const Item& a, const Item& b, const QString& def) {
    const QString into = def.isEmpty() ? QStringLiteral("the default branch") : def;
    const QString later = QStringLiteral("merge one, then update the other onto %1 before merging it").arg(into);
    if (waitingToStart(a))
        return QStringLiteral("%1 To run this after %2 instead, add after: [%2] to it; otherwise %3.")
            .arg(b.state == State::Done ? QStringLiteral("This can start now.") : QStringLiteral("Both can run."), b.id, later);
    if (waitingToStart(b))
        return QStringLiteral("%1 To make %2 wait for this one, add after: [%3] to %2; otherwise %4.")
            .arg(a.state == State::Done ? QStringLiteral("%1 can start now.").arg(b.id) : QStringLiteral("Both can run."), b.id, a.id, later);
    if (a.state != State::Done && b.state == State::Done)
        return QStringLiteral("%1 is accepted: merge it first, then update this one onto %2 before merging it.").arg(b.id, into);
    if (a.state == State::Done && b.state != State::Done)
        return QStringLiteral("This one is accepted: merge it first, then update %1 onto %2 before merging it.").arg(b.id, into);
    return later.left(1).toUpper() + later.mid(1) + QLatin1Char('.');
}

}  // namespace

QString plannedPath(const QString& raw, QString* why) {
    auto bad = [why](const QString& reason) {
        if (why) *why = reason;
        return QString();
    };
    const QString p = raw.trimmed();
    if (p.isEmpty()) return bad(QStringLiteral("is empty"));
    if (p.startsWith(QLatin1Char('/')) || p == QLatin1String("~") || p.startsWith(QLatin1String("~/")))
        return bad(QStringLiteral("is absolute: write it from the repository's top folder"));
    // A list is split at its commas, quoted or not: a quote left over is half a path.
    if (p.contains(QLatin1Char('"'))) return bad(QStringLiteral("has a quote or a comma in it: name its folder instead"));
    if (p.contains(QLatin1Char('*')) || p.contains(QLatin1Char('?')))
        return bad(QStringLiteral("has a wildcard: name the file, or the folder for everything in it"));
    const QString clean = QDir::cleanPath(p);
    if (clean == QLatin1String("..") || clean.startsWith(QLatin1String("../"))) return bad(QStringLiteral("is outside the repository"));
    if (clean == QLatin1String(".")) return bad(QStringLiteral("is the whole repository: name files or folders in it"));
    return clean;
}

QString plannedPathsError(const Item& item) {
    for (const QString& p : item.paths) {
        QString why;
        if (plannedPath(p, &why).isEmpty()) return QStringLiteral("planned path '%1' %2").arg(p, why);
    }
    return {};
}

QHash<QString, QJsonObject> overlaps(const QList<Item>& items, const OverlapFacts& facts) {
    QHash<QString, const Item*> byId;
    for (const Item& it : items) byId.insert(it.id, &it);
    QList<Touched> open;
    QHash<QString, QSet<QString>> before;  // all an item is after, through others too
    for (const Item* it : panelOrder(items)) {
        if (it->state == State::Dropped || facts.settled.contains(it->id)) continue;
        open << touchedBy(*it, facts);
        QSet<QString>& up = before[it->id];
        QStringList todo = it->after;
        while (!todo.isEmpty()) {
            const QString id = todo.takeLast();
            if (up.contains(id)) continue;
            up.insert(id);
            if (const Item* d = byId.value(id)) todo += d->after;
        }
    }

    QHash<QString, QJsonObject> out;
    for (const Touched& a : open) {
        QJsonArray with;
        QStringList unknown;
        bool compared = false;
        for (const Touched& b : open) {
            const Item &x = *a.item, &y = *b.item;
            if (x.id == y.id || before[x.id].contains(y.id) || before[y.id].contains(x.id)) continue;
            compared = true;
            if (!b.unknown.isEmpty()) unknown << y.id;
            const QMap<QString, Sides> hits = shared(a, b);
            if (hits.isEmpty()) continue;
            // What both have changed already first, then by name.
            QStringList order = hits.keys();
            std::stable_sort(order.begin(), order.end(), [&](const QString& l, const QString& r) {
                return (hits[l].a && hits[l].b) > (hits[r].a && hits[r].b);
            });
            QJsonArray paths;
            QStringList named;
            for (const QString& p : order) {
                const Sides s = hits[p];
                auto word = [](bool changed) { return changed ? QStringLiteral("changed") : QStringLiteral("planned"); };
                if (paths.size() < kOverlapPaths)
                    paths << QJsonObject{{QStringLiteral("path"), p}, {QStringLiteral("this"), word(s.a)}, {QStringLiteral("other"), word(s.b)}};
                if (named.size() < kTextPaths) named << (s.a && s.b ? p : p + QStringLiteral(" (planned)"));
            }
            QString files = named.join(QStringLiteral(", "));
            if (order.size() > named.size()) files += QStringLiteral(" and %1 more").arg(order.size() - named.size());
            QJsonObject o{{QStringLiteral("id"), y.id},
                          {QStringLiteral("title"), y.title},
                          {QStringLiteral("state"), stateName(y.state)},
                          {QStringLiteral("paths"), paths},
                          {QStringLiteral("files"), files},
                          {QStringLiteral("text"), QStringLiteral("%1 (%2, %3) touches %4 too").arg(y.id, y.title, stateName(y.state), files)},
                          {QStringLiteral("advice"), adviceFor(x, y, facts.defaultBranch)}};
            if (order.size() > paths.size()) o[QStringLiteral("more")] = int(order.size() - paths.size());
            with << o;
        }
        if (!compared) continue;
        QJsonObject o{{QStringLiteral("with"), with}};
        QStringList says;
        if (!a.unknown.isEmpty()) {
            o[QStringLiteral("self_unknown")] = a.unknown;
            says << QStringLiteral("Can't tell all it touches: %1").arg(a.unknown);
        } else if (with.isEmpty()) {
            says << QStringLiteral("None found in what's planned and changed so far");
        }
        if (!unknown.isEmpty()) {
            o[QStringLiteral("unknown")] = QJsonArray::fromStringList(unknown);
            QStringList some = unknown.mid(0, 5);
            if (unknown.size() > some.size()) some << QStringLiteral("%1 more").arg(unknown.size() - some.size());
            says << QStringLiteral("Can't tell for %1: not all they touch is known").arg(some.join(QStringLiteral(", ")));
        }
        if (!says.isEmpty()) o[QStringLiteral("summary")] = says.join(QStringLiteral(". ")) + QLatin1Char('.');
        out.insert(a.item->id, o);
    }
    return out;
}

}  // namespace queue
