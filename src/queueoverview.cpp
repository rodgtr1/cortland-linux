#include "queueoverview.h"

#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QSet>

namespace queue {

namespace {
QString str(const QJsonObject& o, const char* k) { return o.value(QLatin1String(k)).toString(); }
bool openState(const QJsonObject& pr) {
    const QString state = str(pr, "state");
    return !pr.isEmpty() && (state.isEmpty() || state == QLatin1String("OPEN"));
}
bool asksAgain(const QJsonObject& view) { return str(view, "next_action") == QLatin1String("refresh"); }
}  // namespace

QString OverviewUnit::key() const {
    return QStringList{ready.branch, ready.commit, prUrl, ready.publishedCommit,
                       ready.ready ? QStringLiteral("ready") : QString()}.join(QLatin1Char('\n'));
}

QList<OverviewUnit> overviewUnits(const QString& dir, const QList<Item>& items) {
    QList<OverviewUnit> out;
    QSet<QString> seen;
    for (const Item& it : items) {
        if (!it.stack.isEmpty()) {
            if (seen.contains(it.stack)) continue;
            seen.insert(it.stack);
            const auto st = loadStack(dir, it.stack);
            if (!st) continue;
            // The default branch only names what a PR would go onto, which
            // isn't said here.
            const auto unit = stackUnit(*st, items, {});
            out << OverviewUnit{st->id, st->title, false, st->prUrl, stackReady(*st, items, {}),
                                unit ? unit->phases : QStringList()};
        } else if (it.fixOf.isEmpty() && it.state != State::Dropped) {
            out << OverviewUnit{it.id, it.title, true, it.prUrl, looseReady(it, items, {}), {}};
        }
    }
    return out;
}

QJsonObject overviewFact(const OverviewUnit& unit, const QJsonObject& view, bool merged, bool settled,
                         const QJsonObject& was, bool asked, qint64 seenMs) {
    QJsonObject f{{QStringLiteral("key"), unit.key()}};
    if (settled) f[QStringLiteral("gone")] = true;
    if (merged) f[QStringLiteral("merged")] = true;
    for (const char* k : {"status", "next_action"})
        if (const QString v = str(view, k); !v.isEmpty()) f[QLatin1String(k)] = v;
    if (const QString w = str(view.value(QStringLiteral("base")).toObject(), "waits"); !w.isEmpty())
        f[QStringLiteral("waits")] = w;
    const QJsonObject pr = view.value(QStringLiteral("pr")).toObject();
    if (!str(pr, "url").isEmpty()) {
        QJsonObject p{{QStringLiteral("url"), str(pr, "url")}};
        for (const char* k : {"number", "state"})
            if (pr.contains(QLatin1String(k))) p[QLatin1String(k)] = pr.value(QLatin1String(k));
        if (const QString ci = str(pr.value(QStringLiteral("ci")).toObject(), "state"); !ci.isEmpty())
            p[QStringLiteral("checks")] = ci;
        f[QStringLiteral("pr")] = p;
    }
    if (settled || merged) return f;
    QJsonObject v = view;
    // Not what changes with each look, nor what a next step doesn't go by.
    for (const char* k : {"items", "evidence"}) v.remove(QLatin1String(k));
    if (unit.prUrl.isEmpty()) {
        if (!v.isEmpty()) f[QStringLiteral("view")] = v;
        return f;
    }
    // What it was, while nobody can say what it is.
    const QJsonObject before = str(was, "key") == unit.key() ? was : QJsonObject();
    if (str(pr, "state").isEmpty() && str(before.value(QStringLiteral("pr")).toObject(), "url") == unit.prUrl)
        f[QStringLiteral("pr")] = before.value(QStringLiteral("pr"));
    if (str(view, "status") == QLatin1String("merged")) return f;
    if (!v.isEmpty()) f[QStringLiteral("view")] = v;
    if (!openState(f.value(QStringLiteral("pr")).toObject())) return f;
    // ISO times: the later is the greater.
    const QString seen = seenMs > 0 ? QDateTime::fromMSecsSinceEpoch(seenMs).toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"))
                                    : QString();
    if (!asksAgain(view)) {
        if (const QString at = qMax(seen, str(before, "at")); !at.isEmpty()) f[QStringLiteral("at")] = at;
        return f;
    }
    if (const QString e = str(view.value(QStringLiteral("evidence")).toObject(), "error"); !e.isEmpty()) f[QStringLiteral("error")] = e;
    const QJsonObject last = before.value(QStringLiteral("view")).toObject();
    QJsonObject known = before.value(QStringLiteral("known")).toObject();
    if (!last.isEmpty() && !asksAgain(last)) known = {{QStringLiteral("view"), last}, {QStringLiteral("at"), str(before, "at")}};
    if (!known.isEmpty()) {
        if (const QString at = qMax(seen, str(known, "at")); !at.isEmpty()) known[QStringLiteral("at")] = at;
        else known.remove(QStringLiteral("at"));
        f[QStringLiteral("known")] = known;
    }
    // Not asked yet, as after a restart: that alone needs nobody.
    if (!asked)
        for (const char* k : {"status", "next_action"})
            if (before.contains(QLatin1String(k))) f[QLatin1String(k)] = before.value(QLatin1String(k));
    return f;
}

OverviewRepo overviewRepo(const QString& dir, const OverviewIn& in) {
    OverviewRepo out;
    const QList<OverviewUnit> units = overviewUnits(dir, in.items);
    QHash<QString, const OverviewUnit*> unitById;
    for (const OverviewUnit& u : units) unitById.insert(u.id, &u);

    // Its PR: what's known now, else what was when cortlandd last looked.
    // One that merged or was closed isn't open.
    auto prOf = [&](const OverviewUnit& u) -> QJsonObject {
        if (u.prUrl.isEmpty()) return {};
        QJsonObject pr = in.pr ? in.pr(u.prUrl) : QJsonObject();
        if (pr.isEmpty()) pr = in.facts.value(u.id).toObject().value(QStringLiteral("pr")).toObject();
        if (str(pr, "url") != u.prUrl) pr = {{QStringLiteral("url"), u.prUrl}};
        if (pr.value(QStringLiteral("number")).toInt() == 0)
            if (const int n = prNumber(u.prUrl)) pr[QStringLiteral("number")] = n;
        return pr;
    };

    QJsonArray items;
    for (const Item* it : panelOrder(in.items)) items << toJson(*it);
    // The stacks as queue_list gives them, for panelView to count: accepted
    // work with what git and GitHub last said of it.
    QJsonArray stacks;
    for (const OverviewUnit& u : units) {
        QJsonObject st{{QStringLiteral("id"), u.id}, {QStringLiteral("title"), u.title}};
        if (u.loose) st[QStringLiteral("loose")] = true;
        else if (const auto s = loadStack(dir, u.id)) st[QStringLiteral("items")] = QJsonArray::fromStringList(s->items);
        if (u.ready.ready && !u.ready.dismissed) {
            const QJsonObject fact = in.facts.value(u.id).toObject();
            if (str(fact, "key") != u.key()) {
                out.unknown << u.id;
            } else if (!fact.value(QStringLiteral("gone")).toBool()) {
                QJsonObject ready = stackReadyJson(u.ready, in.items);
                ready[QStringLiteral("merged")] = fact.value(QStringLiteral("merged")).toBool();
                st[QStringLiteral("ready")] = ready;
                const QJsonObject pr = prOf(u);
                QString status = str(fact, "status");
                // Closed since cortlandd looked: it needs the person again.
                if (status == QLatin1String("published") && str(pr, "state") == QLatin1String("CLOSED"))
                    status = QStringLiteral("closed");
                if (!status.isEmpty())
                    st[QStringLiteral("integration")] =
                        QJsonObject{{QStringLiteral("status"), status},
                                    {QStringLiteral("next_action"), str(fact, "next_action")},
                                    {QStringLiteral("pr"), pr},
                                    {QStringLiteral("base"), QJsonObject{{QStringLiteral("waits"), str(fact, "waits")}}}};
            }
        }
        if (!u.loose || st.contains(QStringLiteral("ready"))) stacks << st;
    }

    // Each open PR, with the view its next step comes from. Not one whose
    // card you closed: nobody follows it any more.
    QJsonArray prs;
    for (const OverviewUnit& u : units) {
        if (u.prUrl.isEmpty() || (u.ready.ready && u.ready.dismissed)) continue;
        const QJsonObject fact = in.facts.value(u.id).toObject(), pr = prOf(u);
        if (str(fact, "key") != u.key()) {
            if (!out.unknown.contains(u.id)) out.unknown << u.id;
            continue;
        }
        if (!fact.contains(QStringLiteral("view")) || !openState(pr)) continue;
        QJsonObject o{{QStringLiteral("id"), u.id}, {QStringLiteral("title"), u.title}, {QStringLiteral("loose"), u.loose},
                      {QStringLiteral("pr"), pr}, {QStringLiteral("integration"), fact.value(QStringLiteral("view"))}};
        if (const QJsonObject known = fact.value(QStringLiteral("known")).toObject(); !known.isEmpty())
            o[QStringLiteral("known")] = QJsonObject{{QStringLiteral("integration"), known.value(QStringLiteral("view"))},
                                                     {QStringLiteral("at"), known.value(QStringLiteral("at"))}};
        if (fact.contains(QStringLiteral("error"))) o[QStringLiteral("error")] = fact.value(QStringLiteral("error"));
        prs << o;
    }

    const QJsonObject view = panelView(items, stacks, in.nowMs);
    QJsonArray proposals;
    for (const Proposal& p : loadProposals(dir))
        if (const auto preview = proposalPreview(p))
            proposals << QJsonObject{{QStringLiteral("id"), p.id}, {QStringLiteral("title"), preview->value(QStringLiteral("title"))}};

    // What each needs, as its card says it.
    QHash<QString, QJsonObject> needs;
    QJsonArray ready;
    for (const QJsonValue& v : view.value(QStringLiteral("needs")).toArray()) {
        const QJsonObject card = v.toObject();
        const QString role = str(card, "role"), id = str(card, "id");
        if (role == QLatin1String("stack_ready")) {
            if (str(card.value(QStringLiteral("next")).toObject(), "status") == QLatin1String("published")) continue;  // its PR is open
            QJsonObject r{{QStringLiteral("id"), id}, {QStringLiteral("title"), str(card, "title")},
                          {QStringLiteral("loose"), card.value(QStringLiteral("loose")).toBool()},
                          {QStringLiteral("text"), str(card, "meta")}};
            if (const OverviewUnit* u = unitById.value(id)) {
                const QJsonObject pr = prOf(*u), said = in.facts.value(id).toObject().value(QStringLiteral("view")).toObject();
                if (openState(pr)) r[QStringLiteral("pr")] = pr;
                // Not a view from before its PR was closed.
                else if (!said.isEmpty() && str(said.value(QStringLiteral("pr")).toObject(), "state") == str(pr, "state"))
                    r[QStringLiteral("integration")] = said;
            }
            ready << r;
        } else if (role != QLatin1String("stack_held") && str(card, "kind") != QLatin1String("Unsent")) {
            QString kind = role;
            if (role == QLatin1String("blocked") && !str(card, "blocked_kind").isEmpty()) kind = str(card, "blocked_kind");
            needs.insert(id, {{QStringLiteral("kind"), kind}, {QStringLiteral("text"), str(card, "meta")}});
        }
    }

    QHash<QString, const Item*> byId;
    for (const Item& it : in.items) byId.insert(it.id, &it);
    QJsonArray open;
    for (const Item* it : panelOrder(in.items)) {
        if (it->state == State::Done || it->state == State::Dropped) continue;
        QJsonObject o{{QStringLiteral("id"), it->id}, {QStringLiteral("title"), it->title},
                      {QStringLiteral("state"), stateName(it->state)}};
        const OverviewUnit* unit = unitById.value(unitIdOf(*it, in.items));
        if (!it->stack.isEmpty()) {
            const QString title = unit ? unit->title : QString();
            o[QStringLiteral("stack")] = QJsonObject{{QStringLiteral("id"), it->stack},
                                                     {QStringLiteral("title"), title.isEmpty() ? it->stack : title}};
            // A fix is at the phase it fixes, however deep.
            QString at = it->id;
            QSet<QString> seen;
            while (unit && !unit->phases.contains(at) && !seen.contains(at) && byId.contains(at)) {
                seen.insert(at);
                at = byId.value(at)->fixOf;
            }
            if (const qsizetype n = unit ? unit->phases.indexOf(at) : -1; n >= 0)
                o[QStringLiteral("phase")] = QJsonObject{{QStringLiteral("number"), n + 1},
                                                         {QStringLiteral("total"), unit->phases.size()}};
        }
        if (!it->fixOf.isEmpty()) o[QStringLiteral("fix_of")] = it->fixOf;
        if (in.step && !it->task.isEmpty())
            if (const QJsonObject step = in.step(*it); !step.isEmpty()) o[QStringLiteral("step")] = step;
        if (needs.contains(it->id)) o[QStringLiteral("needs")] = needs.value(it->id);
        if (!it->unsent.isEmpty()) o[QStringLiteral("unsent")] = it->unsentNote;
        if (unit)
            if (const QJsonObject pr = prOf(*unit); openState(pr)) o[QStringLiteral("pr")] = pr;
        open << o;
    }

    const int count = needsYou(view.value(QStringLiteral("counts")).toObject(), proposals.size());
    out.open = !open.isEmpty() || !prs.isEmpty() || count > 0;
    out.json = {{QStringLiteral("needs_you"), count}, {QStringLiteral("items"), open}};
    if (!ready.isEmpty()) out.json[QStringLiteral("ready")] = ready;
    if (!prs.isEmpty()) out.json[QStringLiteral("prs")] = prs;
    if (!proposals.isEmpty()) out.json[QStringLiteral("proposals")] = proposals;
    if (!in.errors.isEmpty()) out.json[QStringLiteral("errors")] = QJsonArray::fromStringList(in.errors);
    return out;
}

QHash<QString, QString> repoLabels(const QStringList& roots) {
    QHash<QString, QString> out;
    for (const QString& root : roots) {
        const QStringList mine = QDir::cleanPath(root).split(QLatin1Char('/'), Qt::SkipEmptyParts);
        qsizetype n = 1;
        for (const QString& other : roots) {
            if (other == root) continue;
            const QStringList theirs = QDir::cleanPath(other).split(QLatin1Char('/'), Qt::SkipEmptyParts);
            qsizetype same = 0;
            while (same < mine.size() && same < theirs.size() &&
                   mine[mine.size() - 1 - same] == theirs[theirs.size() - 1 - same])
                ++same;
            n = qMax(n, same + 1);
        }
        out.insert(root, n > mine.size() ? root : mine.mid(mine.size() - n).join(QLatin1Char('/')));
    }
    return out;
}

}  // namespace queue
