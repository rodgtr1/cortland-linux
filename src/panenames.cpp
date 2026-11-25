#include "panenames.h"

#include <QRegularExpression>
#include <QStringList>

namespace panenames {

namespace {

bool isUuid(const QString& s) {
    static const QRegularExpression re(
        "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
    return re.match(s).hasMatch();
}

bool same(const QString& a, const QString& b) { return a.compare(b, Qt::CaseInsensitive) == 0; }

// "reviewer (3f2a…)" or just the id, for listing candidates in an error.
QString describe(const Pane& p) {
    const QString shortId = p.id.left(8);
    return p.name.isEmpty() ? shortId : QStringLiteral("%1 (%2)").arg(p.name, shortId);
}

}  // namespace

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
    return name.isEmpty() ? QStringLiteral("") : name;
}

QString holderOf(const QString& name, const QList<Pane>& panes, const QString& exceptId) {
    if (name.isEmpty()) return {};
    for (const Pane& p : panes)
        if (p.id != exceptId && same(p.name, name)) return p.id;
    return {};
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

    // Names are unique, but check anyway rather than pick one silently.
    QList<Pane> named;
    for (const Pane& p : panes)
        if (same(p.name, t)) named << p;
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
        for (const Pane& p : inTab) choices << describe(p);
        return failWith(QStringLiteral("Tab \"%1\" has %2 panes; use a pane's name or id: %3")
                            .arg(t)
                            .arg(inTab.size())
                            .arg(choices.join(", ")));
    }
    return failWith(QStringLiteral("No pane or tab named \"%1\"").arg(t));
}

}  // namespace panenames
