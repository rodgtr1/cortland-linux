#include "panenames.h"

#include <QRegularExpression>
#include <QStringList>
#include <QUuid>

namespace panenames {

namespace {

bool isUuid(const QString& s) {
    static const QRegularExpression re(
        "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
    return re.match(s).hasMatch();
}

bool same(const QString& a, const QString& b) { return a.compare(b, Qt::CaseInsensitive) == 0; }

bool looksLikeShortId(const QString& s) {
    static const QRegularExpression re("^#[0-9a-fA-F]{3,12}$|^[0-9]{3,12}$");
    return re.match(s).hasMatch();
}

QStringList idsOf(const QList<Pane>& panes) {
    QStringList ids;
    for (const Pane& p : panes) ids << p.id;
    return ids;
}

// "reviewer (#482)" or just "#482", for listing candidates in an error.
QString describe(const Pane& p, const QStringList& allIds) {
    const QString tag = QLatin1Char('#') + shortId(p.id, allIds);
    return p.name.isEmpty() ? tag : QStringLiteral("%1 (%2)").arg(p.name, tag);
}

}  // namespace

QString shortId(const QString& id, const QStringList& allIds) {
    const QString lower = id.toLower();
    for (int n = 3; n < lower.size(); ++n) {
        const QString tail = lower.right(n);
        bool clash = false;
        for (const QString& other : allIds) {
            if (other.compare(lower, Qt::CaseInsensitive) != 0 && other.endsWith(tail, Qt::CaseInsensitive)) {
                clash = true;
                break;
            }
        }
        if (!clash) return tail;
    }
    return lower;
}

QString newPaneId(const QStringList& taken) {
    QString id;
    // About 1 in 4 UUIDs ends in three digits; with at most 80 panes open
    // nearly every one of those is free. The cap only guards the loop;
    // shortId() lengthens a short id that ends up shared.
    for (int attempt = 0; attempt < 400; ++attempt) {
        id = QUuid::createUuid().toString(QUuid::WithoutBraces).toLower();
        const QString tail = id.right(3);
        if (!tail.at(0).isDigit() || !tail.at(1).isDigit() || !tail.at(2).isDigit()) continue;
        bool used = false;
        for (const QString& other : taken) {
            if (other.endsWith(tail, Qt::CaseInsensitive)) {
                used = true;
                break;
            }
        }
        if (!used) return id;
    }
    return id;
}

QString normalized(const QString& raw, QString* error) {
    const QString name = raw.trimmed();
    if (name.size() > 64) {
        if (error) *error = QStringLiteral("Pane names are at most 64 characters");
        return {};
    }
    for (const QChar c : name) {
        if (c.category() == QChar::Other_Control || c.category() == QChar::Other_Format) {
            if (error) *error = QStringLiteral("Pane names can't contain control characters");
            return {};
        }
    }
    if (isUuid(name)) {
        if (error) *error = QStringLiteral("A pane name can't look like a pane id");
        return {};
    }
    if (looksLikeShortId(name)) {
        if (error) *error = QStringLiteral("A pane name can't look like a short pane id (\"#482\")");
        return {};
    }
    if (isReserved(name)) {
        if (error) *error = QStringLiteral("\"%1\" is a name Cortland uses itself; pick another").arg(name);
        return {};
    }
    return name.isEmpty() ? QStringLiteral("") : name;
}

bool isReserved(const QString& name) {
    const QString plain = name.simplified();
    for (const char* reserved : {"the person", "Cortland", "outside Cortland"})
        if (same(plain, QLatin1String(reserved))) return true;
    return false;
}

QString unlessReserved(const QString& name) { return isReserved(name) ? QString() : name; }

QString holderOf(const QString& name, const QList<Pane>& panes, const QString& exceptId, const QString& replaces) {
    if (name.isEmpty()) return {};
    for (const Pane& p : panes)
        if (p.id != exceptId && !p.exited && !(!replaces.isEmpty() && same(p.id, replaces)) && same(p.name, name))
            return p.id;
    return {};
}

QStringList staleHolders(const QString& name, const QList<Pane>& panes, const QString& exceptId,
                         const QString& replaces) {
    QStringList out;
    if (name.isEmpty()) return out;
    for (const Pane& p : panes)
        if (p.id != exceptId && same(p.name, name) && (p.exited || (!replaces.isEmpty() && same(p.id, replaces))))
            out << p.id;
    return out;
}

QString takenMessage(const QString& name, const QString& holderId, const QList<Pane>& panes) {
    return QStringLiteral("Another pane is already named \"%1\" (#%2)").arg(name, shortId(holderId, idsOf(panes)));
}

QString resolve(const QString& target, const QList<Pane>& panes, QString* error) {
    auto failWith = [error](const QString& message) {
        if (error) *error = message;
        return QString();
    };
    const QString t = target.trimmed();
    if (t.isEmpty()) return failWith(QStringLiteral("No pane given"));

    if (isUuid(t)) {
        const QString id = t.toLower();
        for (const Pane& p : panes)
            if (p.id == id) return id;
        return failWith(QStringLiteral("Pane not found"));
    }

    for (const Pane& p : panes)
        if (!p.alias.isEmpty() && same(p.alias, t)) return p.id;

    const QStringList allIds = idsOf(panes);
    const QString bare = t.startsWith(QLatin1Char('#')) ? t.mid(1) : t;
    QString byShortId;
    for (const Pane& p : panes)
        if (!bare.isEmpty() && same(shortId(p.id, allIds), bare)) byShortId = p.id;
    if (t.startsWith(QLatin1Char('#'))) {
        if (!byShortId.isEmpty()) return byShortId;
        return failWith(QStringLiteral("No pane has the short id %1").arg(t));
    }

    // Names are unique, but check anyway rather than pick one silently.
    QList<Pane> named;
    for (const Pane& p : panes)
        if (same(p.name, t)) named << p;
    if (!byShortId.isEmpty()) {
        if (named.isEmpty() || (named.size() == 1 && named.first().id == byShortId)) return byShortId;
        return failWith(QStringLiteral("\"%1\" is both pane #%1's short id and another pane's name; "
                                       "use #%1 for the first or the full id")
                            .arg(t));
    }
    if (named.size() == 1) return named.first().id;
    if (named.size() > 1) {
        QStringList ids;
        for (const Pane& p : named) ids << p.id;
        return failWith(QStringLiteral("Several panes are named \"%1\": %2").arg(t, ids.join(", ")));
    }

    QStringList tabs;  // matching tab ids, in pane order
    for (const Pane& p : panes)
        if (same(p.tabTitle, t) && !tabs.contains(p.tabId)) tabs << p.tabId;
    if (tabs.size() > 1)
        return failWith(QStringLiteral("Several tabs are titled \"%1\"; name a pane or use its id").arg(t));
    if (tabs.size() == 1) {
        QList<Pane> inTab;
        for (const Pane& p : panes)
            if (p.tabId == tabs.first()) inTab << p;
        if (inTab.size() == 1) return inTab.first().id;
        QStringList choices;
        for (const Pane& p : inTab) choices << describe(p, allIds);
        return failWith(QStringLiteral("Tab \"%1\" has %2 panes; use a pane's name or id: %3")
                            .arg(t)
                            .arg(inTab.size())
                            .arg(choices.join(", ")));
    }
    return failWith(QStringLiteral("No pane or tab named \"%1\"").arg(t));
}

}  // namespace panenames
