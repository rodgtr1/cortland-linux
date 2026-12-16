// The landed-work audit (queueaudit.h; docs/queue.md, "Landed work").

#include "queueaudit.h"

#include <QDateTime>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

// A literal, short: this file is mostly keys and words.
#define S(text) QStringLiteral(text)

namespace queue {

namespace {

QString sha7(const QString& s) { return s.left(7); }
QString normUrl(QString u) {
    u = u.trimmed();
    while (u.endsWith(QLatin1Char('/'))) u.chop(1);
    return u;
}
// A whole commit id, never a name that could move.
bool isCommit(const QString& s) {
    static const QRegularExpression re(QStringLiteral("\\A[0-9a-f]{40}(?:[0-9a-f]{24})?\\z"));
    return re.match(s).hasMatch();
}
QString isoAt(qint64 ms) {
    return QDateTime::fromMSecsSinceEpoch(ms).toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
}
QString count(qsizetype n, const char* one, const char* many) {
    return QStringLiteral("%1 %2").arg(n).arg(QLatin1String(n == 1 ? one : many));
}

// The unit of each item, and what the queue's files record about its PR.
struct Unit {
    QString id, title, prUrl, prBranch, published;
    bool dismissed = false;  // its Ready for PR card was
    bool known = false;      // its stack file, or loose item, is there
};

QString unitOf(const Item& it, const QList<Item>& items) {
    const QString u = unitIdOf(it, items);
    return u.isEmpty() ? it.id : u;
}

QHash<QString, Unit> unitsOf(const QList<Item>& items, const QList<Stack>& stacks) {
    QHash<QString, Unit> out;
    for (const Stack& st : stacks)
        out.insert(st.id, {st.id, st.title, st.prUrl.trimmed(), st.prBranch, st.publishedCommit, !st.dismissed.isEmpty(), true});
    for (const Item& it : items) {
        const QString u = unitOf(it, items);
        if (u == it.id)
            out.insert(u, {u, it.title, it.prUrl.trimmed(), it.prBranch, it.publishedCommit, !it.prDismissed.isEmpty(), true});
        else if (!out.contains(u))
            out.insert(u, {u, {}, {}, {}, {}, false, false});
    }
    return out;
}

// A recorded PR, with what GitHub said of it.
struct Pr {
    QString url, label;
    QStringList units;  // recorded for these
    RemotePr look;
    QString problem;    // why its answer proves nothing; empty when it counts
    bool unanswered = false;  // it's that there's no answer, or an old one: asking again may do
    bool usable() const { return problem.isEmpty(); }
    bool merged() const { return usable() && look.state == QLatin1String("MERGED"); }
};

}  // namespace

QString auditUnit(const QString& id, const QList<Item>& items, const QList<Stack>& stacks) {
    if (isStackId(id)) {
        for (const Stack& st : stacks)
            if (st.id == id) return id;
        for (const Item& it : items)
            if (it.stack == id) return id;
        return {};
    }
    for (const Item& it : items)
        if (it.id == id) return unitOf(it, items);
    return {};
}

QStringList auditPrUrls(const QString& unit, const QList<Item>& items, const QList<Stack>& stacks) {
    QStringList out;
    const QHash<QString, Unit> units = unitsOf(items, stacks);
    for (const Unit& u : units)
        if ((unit.isEmpty() || u.id == unit) && !u.prUrl.isEmpty() && !out.contains(u.prUrl)) out << u.prUrl;
    out.sort();
    return out;
}

QJsonObject audit(const QString& scope, const QList<Item>& items, const AuditFacts& f) {
    QHash<QString, const Item*> byId;
    for (const Item& it : items) byId.insert(it.id, &it);
    const QHash<QString, Unit> units = unitsOf(items, f.stacks);
    const QString def = f.defaultBranch.isEmpty() ? f.localDefault : f.defaultBranch;

    auto has = [&](const QString& a, const QString& b) -> std::optional<bool> {
        if (a.isEmpty() || b.isEmpty()) return std::nullopt;
        if (a == b) return true;
        return f.contains ? f.contains(a, b) : std::nullopt;
    };

    // ---- The evidence: origin's default branch, at one commit ----
    const QString target = f.heads.ok ? f.heads.heads.value(f.defaultBranch) : QString();
    QString evidence = QStringLiteral("fresh"), problem;
    bool usable = false;  // each commit can be looked for in `target`
    QJsonArray next;
    QSet<QString> said;
    auto step = [&](const QString& text, const QString& command = {}, const QString& url = {}) {
        if (said.contains(text)) return;
        said.insert(text);
        QJsonObject o{{S("text"), text}};
        if (!command.isEmpty()) o[S("command")] = command;
        if (!url.isEmpty()) o[S("url")] = url;
        next << o;
    };
    const QString again = QStringLiteral("then verify again");
    if (!f.heads.asked || !f.heads.ok) {
        evidence = QStringLiteral("offline");
        problem = QStringLiteral("couldn't ask origin: %1").arg(f.heads.error.isEmpty() ? QStringLiteral("it wasn't asked") : f.heads.error);
        step(QStringLiteral("Check the connection and the origin remote, %1").arg(again), QStringLiteral("git ls-remote origin"));
    } else if (f.now - f.heads.at > f.freshMs) {
        evidence = QStringLiteral("stale");
        problem = QStringLiteral("origin was last asked %1 min ago").arg((f.now - f.heads.at) / 60000);
        step(QStringLiteral("Verify again"));
    } else if (f.defaultBranch.isEmpty() || !isCommit(target)) {
        evidence = QStringLiteral("missing");
        problem = f.defaultBranch.isEmpty() ? QStringLiteral("origin doesn't say which branch is its default")
                                            : QStringLiteral("origin has no %1").arg(f.defaultBranch);
        step(QStringLiteral("Set the default branch on origin, %1").arg(again), QStringLiteral("git ls-remote --symref origin HEAD"));
    } else if (!f.targetHere) {
        evidence = QStringLiteral("missing");
        problem = QStringLiteral("origin's %1 is at %2, which this repository doesn't have yet").arg(def, sha7(target));
        step(QStringLiteral("Fetch origin, %1").arg(again), QStringLiteral("git fetch origin"));
    } else {
        usable = true;
        if (f.targetAfter.isEmpty()) {
            evidence = QStringLiteral("missing");
            problem = QStringLiteral("origin couldn't be asked again, so %1 may have moved from %2").arg(def, sha7(target));
            step(QStringLiteral("Verify again"));
        } else if (f.targetAfter != target) {
            evidence = QStringLiteral("moved");
            problem = QStringLiteral("%1 moved from %2 to %3 during the audit").arg(def, sha7(target), sha7(f.targetAfter));
            step(QStringLiteral("Fetch origin, %1").arg(again), QStringLiteral("git fetch origin"));
        }
    }
    if (f.queueMoved && evidence == QLatin1String("fresh")) {
        evidence = QStringLiteral("moved");
        problem = QStringLiteral("the queue changed during the audit");
        step(QStringLiteral("Verify again"));
    }

    // ---- The recorded PRs ----
    QList<Pr> prs;
    QHash<QString, int> prAt;  // normalized URL → its place in `prs`
    for (const Unit& u : units) {
        if (u.prUrl.isEmpty()) continue;
        const QString key = normUrl(u.prUrl);
        if (!prAt.contains(key)) {
            prAt.insert(key, int(prs.size()));
            Pr p;
            p.url = u.prUrl;
            const int n = prNumber(u.prUrl);
            p.label = n ? QStringLiteral("PR #%1").arg(n) : QStringLiteral("the PR %1").arg(u.prUrl);
            p.look = f.prs.value(u.prUrl);
            const RemotePr& l = p.look;
            const bool settled = l.ok && l.state == QLatin1String("MERGED") && !l.headRefOid.isEmpty() && !l.mergeCommit.isEmpty();
            if (!l.asked) p.problem = QStringLiteral("GitHub wasn't asked about %1").arg(p.label);
            else if (!l.ok) p.problem = QStringLiteral("couldn't ask GitHub about %1: %2").arg(p.label, l.error);
            else if (!settled && f.now - l.at > f.freshMs) p.problem = QStringLiteral("GitHub's answer about %1 is out of date").arg(p.label);
            else if (normUrl(l.url) != key || l.number != n)
                p.problem = QStringLiteral("GitHub's answer for %1 is another pull request (%2)").arg(p.label, l.url);
            else if (l.crossRepository) p.problem = QStringLiteral("%1's head is in another repository").arg(p.label);
            else if (l.state == QLatin1String("MERGED") && !settled)
                p.problem = QStringLiteral("%1 was merged, but GitHub didn't say which commit it had or which one merged it").arg(p.label);
            p.unanswered = !l.asked || !l.ok || (!settled && f.now - l.at > f.freshMs);
            prs << p;
        }
        Pr& p = prs[prAt.value(key)];
        p.units << u.id;
        if (p.usable() && !u.prBranch.isEmpty() && p.look.headRefName != u.prBranch)
            p.problem = QStringLiteral("%1's head is %2, not the recorded %3").arg(p.label, p.look.headRefName, u.prBranch);
    }
    std::sort(prs.begin(), prs.end(), [](const Pr& a, const Pr& b) {
        const int x = prNumber(a.url), y = prNumber(b.url);
        return x != y ? x < y : a.url < b.url;
    });
    prAt.clear();
    for (int i = 0; i < prs.size(); ++i) {
        prs[i].units.sort();
        prAt.insert(normUrl(prs[i].url), i);
    }
    // Whether a PR is how `c` would have got in: its head has it, and its
    // base didn't before it merged. Later PRs' heads have all of the default
    // branch's history, which isn't theirs.
    auto brings = [&](const Pr& p, const QString& c, bool own, bool landed) {
        if (!p.usable() || !has(c, p.look.headRefOid).value_or(false)) return false;
        if (!p.merged()) return !landed;
        const QString before = f.before.value(p.look.mergeCommit);
        return before.isEmpty() ? own : !has(c, before).value_or(!own);
    };

    // ---- Every item, from the files ----
    struct Row {
        const Item* it;
        QString unit, kind, status, how, why;
        QList<int> prs;  // those that bring it
    };
    QList<Row> rows;
    QJsonArray unresolved, excluded, gaps;
    auto gap = [&](const QString& kind, const QString& text) { gaps << QJsonObject{{S("kind"), kind}, {S("text"), text}}; };
    QHash<QString, const Stack*> stackById;
    QHash<QString, QString> listedBy;  // item → a stack file listing it
    for (const Stack& st : f.stacks) {
        stackById.insert(st.id, &st);
        for (const QString& id : st.items) listedBy.insert(id, st.id);
    }
    auto inScope = [&](const Item& it) {
        return scope.isEmpty() || unitOf(it, items) == scope || listedBy.value(it.id) == scope;
    };
    auto describe = [&](const Item& it) {
        const Item* of = byId.value(it.fixOf);
        QJsonObject o{{S("id"), it.id},
                      {S("title"), it.title},
                      {S("kind"), it.fixOf.isEmpty() ? (it.stack.isEmpty() ? S("item") : S("phase")) : S("fix")},
                      {S("unit"), unitOf(it, items)},
                      {S("state"), stateName(it.state)}};
        if (!it.fixOf.isEmpty()) o[S("fix_of")] = it.fixOf;
        if (of && of->state == State::Dropped) o[S("under_dropped")] = true;
        if (units.value(unitOf(it, items)).dismissed) o[S("dismissed")] = true;
        if (!it.acceptedCommit.isEmpty()) o[S("accepted_commit")] = it.acceptedCommit;
        return o;
    };
    QSet<QString> noFile;  // stacks named and gone, said once
    for (const Item* it : panelOrder(items)) {
        if (!inScope(*it)) continue;
        if (!it->stack.isEmpty() && !stackById.contains(it->stack) && !noFile.contains(it->stack)) {
            noFile.insert(it->stack);
            gap(S("missing_unit"), QStringLiteral("Stack %1's file is missing or unreadable: which items it had, and its PR, can't be told").arg(it->stack));
        }
        if (!it->fixOf.isEmpty() && !byId.contains(it->fixOf))
            gap(S("missing_unit"), QStringLiteral("%1 fixes %2, whose record is gone: whether that was accepted, and its PR, can't be told").arg(it->id, it->fixOf));
        else if (unitIdOf(*it, items).isEmpty())
            gap(S("missing_unit"), QStringLiteral("%1's fix_of leads to no stack or loose item").arg(it->id));
        if (const QString by = listedBy.value(it->id); !by.isEmpty() && by != it->stack)
            gap(S("conflict"), QStringLiteral("Stack %1 lists %2, which says it's in %3").arg(by, it->id, it->stack.isEmpty() ? S("no stack") : it->stack));
        if (it->state == State::Dropped) {
            QJsonObject o = describe(*it);
            o[S("line")] = QStringLiteral("%1 · %2: dropped%3").arg(it->id, it->title,
                it->acceptedCommit.isEmpty() ? QString() : QStringLiteral(" (it had been accepted at %1)").arg(sha7(it->acceptedCommit)));
            excluded << o;
        } else if (it->state != State::Done) {
            QJsonObject o = describe(*it);
            const bool draft = it->state == State::Draft;
            o[S("line")] = QStringLiteral("%1 · %2%3: %4").arg(it->id, it->title,
                it->fixOf.isEmpty() ? QString() : QStringLiteral(" (fix of %1)").arg(it->fixOf),
                draft ? S("a draft, not marked ready") : QStringLiteral("not accepted yet (%1)").arg(stateName(it->state)));
            unresolved << o;
        } else {
            rows << Row{it, unitOf(*it, items), {}, {}, {}, {}, {}};
        }
    }
    for (const Stack& st : f.stacks) {
        if (!scope.isEmpty() && st.id != scope) continue;
        for (const QString& id : st.items)
            if (!byId.contains(id))
                gap(S("missing_item"), QStringLiteral("Stack %1 lists %2, whose record is gone or unreadable: whether it was accepted can't be told").arg(st.id, id));
    }
    // An unreadable file may be of any stack.
    for (const QString& e : f.errors) gap(S("unreadable"), QStringLiteral("Couldn't read %1").arg(e));
    if (!gaps.isEmpty())
        step(QStringLiteral("Look at the missing or unreadable records in .cortland/queue, %1").arg(again));

    // ---- Each accepted revision ----
    QJsonArray accepted;
    QHash<QString, int> counts;
    QSet<QString> noRecordUnits;
    QJsonArray missingPrs;
    for (Row& r : rows) {
        const Item& it = *r.it;
        const QString c = it.acceptedCommit;
        const Unit u = units.value(r.unit);
        const int ownAt = u.prUrl.isEmpty() ? -1 : prAt.value(normUrl(u.prUrl), -1);
        auto own = [&](int i) { return i == ownAt; };
        auto set = [&](const char* status, const QString& why, const char* how = "") {
            r.status = QLatin1String(status);
            r.why = why;
            r.how = QLatin1String(how);
        };
        const QString branch = it.branch.isEmpty() ? S("its branch") : it.branch;
        const QString card = u.dismissed ? S(" (its Ready for PR card was dismissed)") : S(" (Open PR, on its card in the Queue panel)");
        // What its own PR brought in, if that's merged and in the target.
        const QString landedHead = usable && ownAt >= 0 && prs[ownAt].merged() && has(prs[ownAt].look.mergeCommit, target).value_or(false)
                                       ? prs[ownAt].look.headRefOid : QString();
        // One PR for all that's built on it: from the newest accepted commit
        // of its unit that has this one.
        const Item* tip = &it;
        QStringList carried;
        if (usable && isCommit(c)) {
            for (const Row& x : std::as_const(rows))
                if (x.unit == r.unit && x.it->acceptedCommit != tip->acceptedCommit && has(tip->acceptedCommit, x.it->acceptedCommit).value_or(false)) tip = x.it;
            for (const Row& x : std::as_const(rows))
                if (x.unit == r.unit && has(x.it->acceptedCommit, tip->acceptedCommit).value_or(false) &&
                    !has(x.it->acceptedCommit, target).value_or(false) && !has(x.it->acceptedCommit, landedHead).value_or(false))
                    carried << x.it->id;
        }
        const QString newPr = QStringLiteral("Open a PR from %1 at %2 onto %3, and merge it: it has %4")
                                  .arg(tip->branch.isEmpty() ? branch : tip->branch, sha7(tip->acceptedCommit), def,
                                       carried.isEmpty() ? it.id : carried.join(QStringLiteral(", ")));

        // What `c` became: itself, then the commit each PR that had it was
        // merged as, so a squash into a parent's branch is followed to where
        // that branch went.
        QStringList forms{c};
        QList<int> via;
        bool landed = false, direct = false;
        if (usable && isCommit(c)) {
            direct = landed = has(c, target).value_or(false);
            for (bool grew = !landed; grew && !landed;) {
                grew = false;
                for (int i = 0; i < prs.size() && !landed; ++i) {
                    const RemotePr& l = prs[i].look;
                    if (!prs[i].merged() || via.contains(i)) continue;
                    bool holds = false;
                    for (const QString& x : std::as_const(forms)) holds = holds || has(x, l.headRefOid).value_or(false);
                    if (!holds) continue;
                    via << i;
                    grew = true;
                    if (!forms.contains(l.mergeCommit)) forms << l.mergeCommit;
                    landed = has(l.mergeCommit, target).value_or(false);
                }
            }
        }
        if (isCommit(c))
            for (int i = 0; i < prs.size(); ++i)
                if (brings(prs[i], c, own(i), direct) || (!direct && via.contains(i))) r.prs << i;

        const Pr* p = ownAt >= 0 ? &prs[ownAt] : nullptr;
        // A PR of another unit that couldn't be asked, and had this commit by
        // Cortland's record: it may be what carried it.
        const Pr* other = nullptr;
        for (int i = 0; i < prs.size() && !other; ++i)
            if (!prs[i].usable() && !own(i))
                for (const QString& id : prs[i].units)
                    if (has(c, units.value(id).published).value_or(false)) other = &prs[i];

        if (!isCommit(c)) {
            set("unverifiable", QStringLiteral("no record of which commit was accepted, so there's nothing to look for"));
            step(QStringLiteral("Check %1's work (%2) against %3 by hand; a retry and a new accept would record its commit").arg(it.id, branch, def));
        } else if (!usable) {
            set("unknown", S("not looked for"));
        } else if (direct) {
            set("landed", u.prUrl.isEmpty() ? QStringLiteral("in %1's history; no PR is recorded for it").arg(def)
                                            : QStringLiteral("in %1's history").arg(def), "ancestry");
        } else if (landed) {
            QStringList path;
            for (int i : std::as_const(via))
                path << QStringLiteral("%1 had it and was merged into %2 as %3").arg(prs[i].label, prs[i].look.baseRefName, sha7(prs[i].look.mergeCommit));
            set("landed", QStringLiteral("%1, which is in %2's history").arg(path.join(QStringLiteral("; ")), def), "pr");
        } else if (!has(c, target)) {
            set("unknown", QStringLiteral("this repository doesn't have %1, so it can't be looked for").arg(sha7(c)));
            step(QStringLiteral("Get %1's accepted commit back, %2").arg(it.id, again), QStringLiteral("git fetch origin %1").arg(c));
        } else if (f.shallow) {
            set("unknown", QStringLiteral("not found, but this repository's history is cut short (a shallow clone)"));
            step(QStringLiteral("Fetch the whole history, %1").arg(again), QStringLiteral("git fetch --unshallow origin"));
        } else if (p && !p->usable()) {
            const bool ask = p->unanswered;
            set(ask ? "unknown" : "unverifiable", QStringLiteral("not in %1's history, and %2: a squash merge can't be ruled out").arg(def, p->problem));
            step(ask ? QStringLiteral("See that gh can read %1, %2").arg(p->label, again) : QStringLiteral("Look at %1 by hand").arg(p->label),
                 ask ? QStringLiteral("gh pr view %1").arg(p->url) : QString(), p->url);
        } else if (other) {
            set("unknown", QStringLiteral("not in %1's history; %2").arg(def, other->problem));
            step(QStringLiteral("See that gh can read %1, %2").arg(other->label, again), QStringLiteral("gh pr view %1").arg(other->url), other->url);
        } else if (f.copied && f.copied(c, it.baseCommit)) {
            set("unverifiable", QStringLiteral("not in %1's history, but each of its commits has an identical change there: probably rebased or "
                                               "cherry-picked, which nothing ties to the accepted %2").arg(def, sha7(c)));
            step(QStringLiteral("Compare %1's accepted commits with their copies in %2 by hand").arg(it.id, def),
                 QStringLiteral("git cherry -v %1 %2").arg(target, c));
        } else if (!via.isEmpty()) {
            // A PR that had it was merged, and that merge isn't in `target`.
            const Pr& last = prs[via.last()];
            const QString into = last.look.baseRefName, as = sha7(last.look.mergeCommit);
            if (into == def) {
                set("unverifiable", QStringLiteral("%1 had it and was merged into %2 as %3, which isn't in %2 at %4: %2 may have been rewritten since")
                                        .arg(last.label, def, as, sha7(target)));
                step(QStringLiteral("Find out what became of %1 (%2's merge) in %3").arg(as, last.label, def), {}, last.url);
            } else {
                set("absent", QStringLiteral("%1 was merged into %2, not %3, and %3 doesn't have that merge (%4)").arg(last.label, into, def, as));
                if (f.heads.heads.contains(into))
                    step(QStringLiteral("Open a PR from %1 onto %2, and merge it: it has work that was merged there and not into %2").arg(into, def),
                         QStringLiteral("git log --oneline %1..%2").arg(target, f.heads.heads.value(into)));
                else
                    step(QStringLiteral("%1 (origin no longer has %2)").arg(newPr, into));
            }
        } else if (!r.prs.isEmpty()) {
            // On a PR that isn't merged.
            const Pr* on = &prs[r.prs.first()];
            for (int i : std::as_const(r.prs))
                if (prs[i].look.state == QLatin1String("OPEN")) on = &prs[i];
            const QString into = on->look.baseRefName;
            if (on->look.state == QLatin1String("OPEN")) {
                set("absent", QStringLiteral("on %1, which is open, not merged").arg(on->label));
                step(into == def ? QStringLiteral("Merge %1 into %2").arg(on->label, def)
                                 : QStringLiteral("Merge %1 into %2, then bring %2 into %3").arg(on->label, into, def), {}, on->url);
            } else {
                set("absent", QStringLiteral("%1 had it and was closed without merging").arg(on->label));
                step(QStringLiteral("Reopen %1 and merge it, or open a new PR for %2").arg(on->label, it.id), {}, on->url);
            }
        } else if (p && p->look.state == QLatin1String("MERGED")) {
            // Its PR merged without it: before it was accepted, or rewritten.
            const std::optional<bool> earlier = has(p->look.headRefOid, c);
            const QString head = sha7(p->look.headRefOid);
            if (!earlier) {
                set("unknown", QStringLiteral("%1 was merged at %2, which this repository doesn't have to compare with").arg(p->label, head));
                step(QStringLiteral("Get %1's head, %2").arg(p->label, again),
                     QStringLiteral("git fetch origin refs/pull/%1/head").arg(p->look.number), p->url);
            } else if (*earlier) {
                set("absent", QStringLiteral("%1 was merged at %2, before this was accepted").arg(p->label, head));
                step(newPr);
            } else {
                set("unverifiable", QStringLiteral("%1 was merged at %2, which neither has %3 nor comes before it: its branch was rewritten, "
                                                   "or went on without this").arg(p->label, head, sha7(c)));
                step(QStringLiteral("Compare %1's accepted commit with what %2 merged, by hand").arg(it.id, p->label),
                     QStringLiteral("git diff %1 %2").arg(c, p->look.headRefOid), p->url);
            }
        } else if (p) {
            set("absent", p->look.state == QLatin1String("OPEN") ? QStringLiteral("not on %1, which is open").arg(p->label)
                                                                 : QStringLiteral("%1 was closed without merging, and without it").arg(p->label));
            if (p->look.state == QLatin1String("OPEN"))
                step(QStringLiteral("Push to PR for %1 (on its card in the Queue panel), then merge %2").arg(r.unit, p->label), {}, p->url);
            else step(newPr);
        } else {
            set("no_record", QStringLiteral("not in %1's history, and no PR is recorded for it: never published, or squashed or rewritten by hand, "
                                            "which can't be told apart").arg(def));
            step(newPr + card + QStringLiteral("; if it was merged by hand, compare the two"),
                 QStringLiteral("git log --oneline %1..%2").arg(target, tip->acceptedCommit));
        }
        ++counts[r.status];

        QJsonObject o = describe(it);
        o[S("status")] = r.status;
        o[S("why")] = r.why;
        if (!r.how.isEmpty()) o[S("how")] = r.how;
        o[S("pr_record")] = !u.known ? S("unit_missing") : u.prUrl.isEmpty() ? S("missing") : S("recorded");
        QJsonArray on;
        for (int i : std::as_const(r.prs)) on << prs[i].url;
        o[S("prs")] = on;
        const QString fix = it.fixOf.isEmpty() ? QString()
                            : QStringLiteral(" (fix of %1%2)").arg(it.fixOf, o.contains(S("under_dropped")) ? S(", which was dropped") : QString());
        o[S("line")] = QStringLiteral("%1 · %2%3 at %4: %5").arg(it.id, it.title, fix, isCommit(c) ? sha7(c) : S("no commit"), r.why);
        accepted << o;
        if (u.prUrl.isEmpty() && !noRecordUnits.contains(r.unit)) {
            noRecordUnits.insert(r.unit);
            QStringList ids;
            for (const Row& x : std::as_const(rows))
                if (x.unit == r.unit) ids << x.it->id;
            missingPrs << QJsonObject{{S("unit"), r.unit}, {S("items"), QJsonArray::fromStringList(ids)},
                                      {S("line"), QStringLiteral("%1: no PR recorded (%2)").arg(r.unit, ids.join(QStringLiteral(", ")))}};
        }
    }

    // ---- PR coverage, apart from what landed ----
    QJsonArray prsOut;
    for (int i = 0; i < prs.size(); ++i) {
        const Pr& p = prs[i];
        QStringList covers;
        bool recorded = scope.isEmpty() || p.units.contains(scope);
        for (const Row& r : std::as_const(rows))
            if (r.prs.contains(i)) covers << r.it->id;
        if (!recorded && covers.isEmpty()) continue;
        QJsonObject o{{S("url"), p.url}, {S("units"), QJsonArray::fromStringList(p.units)}, {S("covers"), QJsonArray::fromStringList(covers)}};
        if (const int n = prNumber(p.url)) o[S("number")] = n;
        QString said;
        if (p.look.ok) {
            o[S("state")] = p.look.state;
            o[S("base")] = p.look.baseRefName;
            o[S("head")] = p.look.headRefOid;
            if (!p.look.mergeCommit.isEmpty()) o[S("merge_commit")] = p.look.mergeCommit;
        }
        if (!p.usable()) {
            o[S("problem")] = p.problem;
            said = p.problem;
        } else {
            const QString state = p.look.state.toLower();
            said = p.merged() ? QStringLiteral("merged into %1").arg(p.look.baseRefName) : QStringLiteral("%1, onto %2").arg(state, p.look.baseRefName);
            said = QStringLiteral("%1, %2; has %3").arg(p.label, said, covers.isEmpty() ? S("none of the accepted work") : covers.join(QStringLiteral(", ")));
        }
        o[S("line")] = said;
        prsOut << o;
    }

    // ---- What it comes to ----
    const qsizetype n = rows.size();
    const int in = counts.value(S("landed")), absent = counts.value(S("absent"));
    const int unsure = int(n) - in - absent;
    const bool fresh = evidence == QLatin1String("fresh");
    const QString at = QStringLiteral("%1 at %2").arg(def, target.isEmpty() ? S("an unknown commit") : sha7(target));
    const QString all = n == 1 ? S("The one accepted item") : QStringLiteral("All %1 accepted items").arg(n);
    QString outcome, headline, tone;
    if (!fresh) {
        outcome = S("unverified");
        headline = QStringLiteral("Can't verify: %1").arg(problem);
    } else if (absent) {
        outcome = S("outstanding");
        headline = QStringLiteral("%1 of %2 accepted %3 in %4").arg(absent).arg(n).arg(absent == 1 ? S("items isn't") : S("items aren't"), at);
        if (n == 1) headline = QStringLiteral("The one accepted item isn't in %1").arg(at);
        if (unsure) headline += QStringLiteral("; %1 more can't be verified").arg(unsure);
    } else if (unsure || !gaps.isEmpty()) {
        outcome = S("unverified");
        headline = unsure ? QStringLiteral("%1 of %2 accepted items can't be verified in %3").arg(unsure).arg(n).arg(at)
                          : QStringLiteral("Can't verify everything: %1 missing or unreadable").arg(count(gaps.size(), "record is", "records are"));
    } else if (!n) {
        outcome = S("nothing_accepted");
        headline = S("Nothing is accepted yet");
    } else if (!unresolved.isEmpty()) {
        outcome = S("landed_open");
        headline = QStringLiteral("%1 reached %2; %3 unresolved").arg(all, at, count(unresolved.size(), "item is", "items are"));
    } else {
        outcome = S("all_clear");
        headline = QStringLiteral("%1 reached %2").arg(all, at);
    }
    if (!unresolved.isEmpty()) step(QStringLiteral("Finish or drop what's unresolved, %1").arg(again));
    tone = outcome == QLatin1String("all_clear") ? S("done") : outcome == QLatin1String("nothing_accepted") ? S("sub") : S("blocked");
    if (outcome == QLatin1String("landed_open")) tone = S("needs");

    QJsonObject ev{{S("state"), evidence}};
    if (!problem.isEmpty()) ev[S("problem")] = problem;
    if (f.heads.asked) ev[S("checked_at")] = isoAt(f.heads.at);
    QJsonObject t{{S("branch"), def}};
    if (!target.isEmpty()) t[S("commit")] = target;
    if (!f.defaultBranch.isEmpty() && f.defaultBranch != f.localDefault) t[S("local_default")] = f.localDefault;
    QJsonObject cs{{S("accepted"), int(n)}, {S("landed"), in}, {S("absent"), absent}, {S("no_record"), counts.value(S("no_record"))},
                   {S("unverifiable"), counts.value(S("unverifiable"))}, {S("unknown"), counts.value(S("unknown"))},
                   {S("unresolved"), int(unresolved.size())}, {S("excluded"), int(excluded.size())}};
    const Unit su = units.value(scope);
    return {{S("scope"), scope.isEmpty() ? QJsonObject{{S("kind"), S("repository")}}
                                         : QJsonObject{{S("kind"), isStackId(scope) ? S("stack") : S("item")}, {S("id"), scope}, {S("title"), su.title}}},
            {S("outcome"), outcome}, {S("all_clear"), outcome == QLatin1String("all_clear")}, {S("headline"), headline}, {S("tone"), tone},
            {S("target"), t}, {S("evidence"), ev}, {S("counts"), cs}, {S("accepted"), accepted}, {S("unresolved"), unresolved},
            {S("excluded"), excluded}, {S("gaps"), gaps}, {S("prs"), prsOut}, {S("missing_prs"), missingPrs}, {S("next"), next},
            {S("note"), QStringLiteral("About integration history: whether each accepted commit reached %1, not whether something reverted it "
                                       "since. Runs removed from Past runs aren't in the queue's files any more, so they aren't here.").arg(def)}};
}

}  // namespace queue
