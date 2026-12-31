// The queue's integration view (docs/queue.md, "Integration"): where each
// stack's or loose item's accepted work stands against origin and its PR, for
// queue_list and queue_show alike. Read-only: nothing here fetches, pushes,
// creates a PR or writes a queue file. What origin and GitHub say is looked up
// off the event loop, a few at a time, kept per repository and reused until
// it's stale; queue_list and queue_show only read what's kept (or, asked to
// refresh, look up first on their own background thread).

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "queue.h"
#include "queuenext.h"
#include "queueoverlap.h"

#include <QDateTime>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutexLocker>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <memory>
#include <optional>

namespace cortlandd {

using namespace daemonqueue;

namespace {

// Each lookup is bounded: git and gh give up after this long.
constexpr int kLookupTimeoutMs = 20000;
// And so is each round of them (kMaxPrLookups).
// How long a PR with no checks yet is asked about as if one were pending:
// GitHub takes a moment to start them after a push.
constexpr qint64 kPrSettlingMs = 3 * 60 * 1000;
// Known ancestry answers kept per daemon, before they're forgotten.
constexpr int kMaxAncestry = 4096;
// And lists of changed files.
constexpr int kMaxChanged = 512;

QString lastLineOf(const QString& err, const QString& fallback) {
    const QString why = err.trimmed().split(QLatin1Char('\n')).last().trimmed();
    return why.isEmpty() ? fallback : why;
}

// Whether a lookup is due: never made, or older than fresh (an answer that
// failed waits as long before it's tried again). A merged PR's answer never
// changes once it says which commit it had, and which one merged it.
bool due(const queue::RemoteLook& l, qint64 now) { return !l.asked || now - l.at > queue::kIntegrationFreshMs; }
bool due(const queue::RemotePr& p, qint64 now) {
    if (settled(p)) return false;
    return due(static_cast<const queue::RemoteLook&>(p), now);
}

}  // namespace

namespace daemonqueue {

QThreadPool* lookupPool() {
    static QThreadPool* pool = [] {
        auto* p = new QThreadPool;
        p->setMaxThreadCount(2);
        return p;
    }();
    return pool;
}

QString prKey(const QString& root, const QString& url) { return root + QLatin1Char('\n') + url; }

bool settled(const queue::RemotePr& p) {
    return p.ok && p.state == QLatin1String("MERGED") && !p.headRefOid.isEmpty() && !p.mergeCommit.isEmpty();
}

bool integrationLookUp(const QString& root, const IntegrationLookups& what, IntegrationCache& cache) {
    bool changed = false;
    if (what.heads) {
        const Git g = git(root, {QStringLiteral("ls-remote"), QStringLiteral("--heads"), QStringLiteral("origin")},
                          kLookupTimeoutMs);
        const qint64 at = QDateTime::currentMSecsSinceEpoch();
        queue::RemoteHeads h;
        if (g.ok) {
            h = queue::remoteHeadsFrom(g.out, at);
        } else {
            h.asked = true;
            h.at = at;
            h.error = lastLineOf(g.err, QStringLiteral("git ls-remote failed"));
        }
        // Before anything goes by these heads: with a PR's new head not here,
        // GitHub's merge of its base would read as someone else's push.
        QList<queue::RemotePr> open;
        if (h.ok) {
            const QMutexLocker lock(&cache.mutex);
            for (auto p = cache.prs.cbegin(); p != cache.prs.cend(); ++p)
                if (p.key().startsWith(root + QLatin1Char('\n')) && p->open()) open << *p;
        }
        for (const queue::RemotePr& p : std::as_const(open))
            if (fetchPrBranches(root, p, h)) changed = true;
        const QMutexLocker lock(&cache.mutex);
        const queue::RemoteHeads old = cache.heads.value(root);
        h.okAt = h.ok ? at : old.okAt;
        // The same answer after a stale one is news too: what wasn't called
        // current for it (merge readiness) is again.
        changed = changed || !old.asked || at - old.at > queue::kIntegrationFreshMs || old.ok != h.ok || old.heads != h.heads ||
                  old.error != h.error;
        cache.heads.insert(root, h);
    }
    for (const QString& url : what.prUrls.mid(0, kMaxPrLookups)) {
        const QString fields = QStringLiteral("url,number,state,headRefName,headRefOid,baseRefName,isCrossRepository,mergeCommit");
        auto ask = [&](const QString& json) {
            return gh(root, {QStringLiteral("pr"), QStringLiteral("view"), url, QStringLiteral("--json"), json}, kLookupTimeoutMs);
        };
        Git v = ask(fields + QStringLiteral(",mergeable,mergeStateStatus,statusCheckRollup"));
        // A token that may not read checks, or an older gh: the PR without them.
        if (!v.ok && (v.err.contains(QLatin1String("not accessible")) || v.err.contains(QLatin1String("Unknown JSON field"))))
            v = ask(fields);
        const qint64 at = QDateTime::currentMSecsSinceEpoch();
        queue::RemotePr p;
        if (v.ok) {
            p = queue::remotePrFromJson(v.out.toUtf8(), at);
            p.checkList = checksWithReasons(root, p, cache);
        } else {
            p.asked = true;
            p.at = at;
            const QString why = queue::ghFailure(v.err.trimmed().isEmpty() ? v.out : v.err);
            p.error = QStringLiteral("gh couldn't look it up: %1").arg(why.isEmpty() ? QStringLiteral("gh failed") : why);
        }
        queue::RemoteHeads heads;
        {
            const QMutexLocker lock(&cache.mutex);
            heads = cache.heads.value(root);
        }
        if (fetchPrBranches(root, p, heads)) changed = true;
        const QMutexLocker lock(&cache.mutex);
        const QString key = prKey(root, url);
        const queue::RemotePr old = cache.prs.value(key);
        p.headSince = old.headSince && (!p.ok || old.headRefOid == p.headRefOid) ? old.headSince : at;
        p.failures = p.ok ? 0 : old.failures + 1;
        p.okAt = p.ok ? at : old.okAt;
        // GitHub may still answer for the commit before the one origin has.
        const QString onOrigin = cache.heads.value(root).heads.value(p.headRefName);
        // Or with a job's old result, just after Re-run CI.
        if (const auto reruns = cache.reruns.find(key); reruns != cache.reruns.end()) {
            const auto over = [at](QHash<QString, queue::Rerun>::iterator r) { return r.value().error.isEmpty() && at - r.value().at > queue::kRerunSettlingMs; };
            if (reruns->removeIf(over) > 0) changed = true;
        }
        const QHash<QString, queue::Rerun> reruns = cache.reruns.value(key);
        const bool rerun = std::any_of(p.checkList.cbegin(), p.checkList.cend(), [&reruns](const QJsonValue& v) {
            const QJsonObject c = v.toObject();
            const auto r = reruns.constFind(c.value(QStringLiteral("url")).toString());
            return c.value(QStringLiteral("state")).toString() == QLatin1String("fail") && r != reruns.cend() && r->error.isEmpty();
        });
        // Or before Update branch's merge is there.
        if (const auto u = cache.branchUpdates.constFind(key);
            p.ok && u != cache.branchUpdates.cend() &&
            (u->head != p.headRefOid || (u->error.isEmpty() && at - u->at > queue::kRerunSettlingMs))) {
            cache.branchUpdates.erase(u);
            changed = true;
        }
        const bool updating = cache.branchUpdates.contains(key) && cache.branchUpdates.value(key).error.isEmpty();
        const bool young = (p.checkList.isEmpty() && at - p.headSince < kPrSettlingMs) ||
                           (!onOrigin.isEmpty() && onOrigin != p.headRefOid) || rerun || updating;
        p.dueAt = at + qint64(double(queue::prRefreshMs(p, young, QRandomGenerator::global()->generateDouble())) * cache.prPace);
        const QLatin1String merged("MERGED");
        if (p.ok && p.state == merged && !(old.ok && old.state == merged)) cache.prMergedAt.insert(root, at);
        changed = changed || !old.asked || old.ok != p.ok || old.error != p.error || old.state != p.state ||
                  old.headRefOid != p.headRefOid || old.headRefName != p.headRefName ||
                  old.baseRefName != p.baseRefName || old.url != p.url || old.number != p.number ||
                  old.mergeCommit != p.mergeCommit || old.crossRepository != p.crossRepository ||
                  old.checks != p.checks || old.checkList != p.checkList || old.mergeState != p.mergeState ||
                  old.mergeable != p.mergeable;
        cache.prs.insert(key, p);
    }
    return changed;
}

bool originHead(const QString& root, const QString& branch, QString* sha, QString* why) {
    const Git ls = git(root, {QStringLiteral("ls-remote"), QStringLiteral("--heads"), QStringLiteral("origin"),
                              QStringLiteral("refs/heads/") + branch});
    if (!ls.ok) {
        *why = lastLineOf(ls.err, QStringLiteral("git ls-remote failed"));
        return false;
    }
    const QStringList lines = ls.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (lines.size() > 1) {
        *why = QStringLiteral("origin has more than one %1").arg(branch);
        return false;
    }
    *sha = lines.isEmpty() ? QString() : lines.first().section(QLatin1Char('\t'), 0, 0).trimmed();
    return true;
}

bool isCommitId(const QString& s) {
    static const QRegularExpression re(QStringLiteral("\\A[0-9a-f]{40}(?:[0-9a-f]{24})?\\z"));
    return re.match(s).hasMatch();
}

QString branchCommit(const QString& root, const QString& ref, Fetch fetch) {
    const Git g = git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                             ref + QStringLiteral("^{commit}")}, 60000, fetch);
    return g.ok ? g.out.trimmed() : QString();
}

queue::Tip tipsOf(const QString& root) {
    auto known = std::make_shared<QHash<QString, QString>>();
    return [root, known](const QString& branch) {
        // "HEAD": the main checkout is on no branch (defaultBranch).
        if (!known->contains(branch))
            known->insert(branch, branchCommit(root, branch == QLatin1String("HEAD") ? branch : QStringLiteral("refs/heads/") + branch));
        return known->value(branch);
    };
}

queue::Landed landedCheck(const QString& root, const QList<queue::Item>& items, const QString& def, const QString& target,
                          IntegrationCache& cache, bool refresh, IntegrationLookups* next) {
    auto known = std::make_shared<QHash<QString, queue::Landing>>();
    auto originTarget = std::make_shared<std::optional<QString>>();
    return [=, &items, &cache](const queue::Item& dep) -> queue::Landing {
        if (const auto i = known->constFind(dep.id); i != known->cend()) return *i;
        if (!*originTarget) *originTarget = branchCommit(root, QStringLiteral("refs/remotes/origin/") + def);
        queue::LandingFacts f;
        f.defaultBranch = def;
        f.target = target;
        f.originTarget = **originTarget;
        // Between two commits, so an answer kept never goes stale. Not the
        // views' "once merged, always merged": the default branch may have
        // been rewritten, and a worker starts from what it is now.
        f.contains = [&](const QString& a, const QString& b) -> std::optional<bool> {
            const QString key = root + QLatin1Char('\n') + a + QLatin1Char('\n') + b;
            {
                const QMutexLocker lock(&cache.mutex);
                if (const auto i = cache.ancestry.constFind(key); i != cache.ancestry.cend()) return *i;
            }
            const Git g = git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), a, b});
            if (g.code != 0 && g.code != 1) return std::nullopt;  // one of them isn't here
            const QMutexLocker lock(&cache.mutex);
            if (cache.ancestry.size() > kMaxAncestry) cache.ancestry.clear();
            cache.ancestry.insert(key, g.code == 0);
            return g.code == 0;
        };
        queue::Landing l = queue::landing(dep, f);
        if (!l.landed) {
            // Not by ancestry: what the PR of its stack (or loose item) says.
            const QString unit = queue::unitIdOf(dep, items);
            if (queue::isStackId(unit)) {
                if (const auto st = queue::loadStack(queue::queueDir(root), unit)) f.prUrl = st->prUrl;
            } else {
                for (const queue::Item& it : items)
                    if (it.id == unit) f.prUrl = it.prUrl;
            }
            if (!f.prUrl.isEmpty()) {
                auto kept = [&] {
                    const QMutexLocker lock(&cache.mutex);
                    return cache.prs.value(prKey(root, f.prUrl));
                };
                f.pr = kept();
                if (refresh) {
                    integrationLookUp(root, {false, {f.prUrl}}, cache);
                    f.pr = kept();
                } else if (next && due(f.pr, QDateTime::currentMSecsSinceEpoch()) && !next->prUrls.contains(f.prUrl)) {
                    next->prUrls << f.prUrl;
                }
                l = queue::landing(dep, f);
            }
        }
        known->insert(dep.id, l);
        return l;
    };
}

QJsonArray integrationViews(const QString& root, const QList<queue::Item>& items, const QString& def, const Refs* knownRefs,
                            IntegrationCache& cache, const QString& only, bool refresh, IntegrationLookups* next) {
    const QString qdir = queue::queueDir(root);
    // The units: every stack with items, and every loose item done or with a
    // PR, in the panel's order.
    QList<queue::IntegrationUnit> units;
    QSet<QString> seen;
    for (const queue::Item* it : queue::panelOrder(items)) {
        if (!it->stack.isEmpty()) {
            if (seen.contains(it->stack) || (!only.isEmpty() && it->stack != only)) continue;
            seen.insert(it->stack);
            if (const auto st = queue::loadStack(qdir, it->stack))
                if (auto u = queue::stackUnit(*st, items, def)) units << *u;
            continue;
        }
        if (!it->fixOf.isEmpty() || (!only.isEmpty() && it->id != only)) continue;
        if (it->state != queue::State::Done && it->prUrl.isEmpty()) continue;
        if (auto u = queue::looseUnit(*it, items, def)) units << *u;
    }
    if (units.isEmpty()) return {};

    if (refresh) {
        IntegrationLookups now{true, {}};
        for (const queue::IntegrationUnit& u : units)
            if (!u.prUrl.isEmpty() && !now.prUrls.contains(u.prUrl)) now.prUrls << u.prUrl;
        integrationLookUp(root, now, cache);
    }

    const Refs refs = knownRefs ? *knownRefs : loadRefs(root);
    QString targetLocal;
    for (const QString& ref : {QStringLiteral("refs/remotes/origin/") + def, QStringLiteral("refs/heads/") + def}) {
        targetLocal = branchCommit(root, ref);
        if (!targetLocal.isEmpty()) break;
    }
    queue::RemoteHeads heads;
    {
        const QMutexLocker lock(&cache.mutex);
        heads = cache.heads.value(root);
    }
    // Ancestry between commits never changes: each answer kept. A commit
    // found in the default branch stays merged as that branch moves on.
    const QString originDef = heads.ok ? heads.heads.value(def) : QString();
    auto contains = [&](const QString& a, const QString& b) -> std::optional<bool> {
        const QString key = root + QLatin1Char('\n') + a + QLatin1Char('\n') + b;
        const QString mergedKey = root + QStringLiteral("\nmerged\n") + a;
        const bool target = b == targetLocal || b == originDef;
        {
            const QMutexLocker lock(&cache.mutex);
            if (const auto i = cache.ancestry.constFind(key); i != cache.ancestry.cend()) return *i;
            if (target && cache.ancestry.value(mergedKey)) return true;
        }
        const Git g = git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), a, b});
        if (g.code != 0 && g.code != 1) return std::nullopt;  // one of them isn't here
        const QMutexLocker lock(&cache.mutex);
        if (cache.ancestry.size() > kMaxAncestry) cache.ancestry.clear();
        cache.ancestry.insert(key, g.code == 0);
        if (target && g.code == 0) cache.ancestry.insert(mergedKey, true);
        return g.code == 0;
    };

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const QJsonObject results = candidateResults(root);
    QJsonArray out;
    bool headsWanted = false;
    for (const queue::IntegrationUnit& u : units) {
        queue::IntegrationFacts f;
        f.defaultBranch = def;
        f.targetLocal = targetLocal;
        f.heads = heads;
        f.now = now;
        f.contains = contains;
        if (!u.prUrl.isEmpty()) {
            f.pr = knownPr(prKey(root, u.prUrl), cache);
            f.freshMs = queue::kPrFreshMs;
        }
        // Where Open PR would aim, from git's record of origin (no network).
        QString branch;
        for (const QString& id : u.order)
            for (const queue::Item& it : items)
                if (it.id == id && it.state == queue::State::Done && !it.branch.isEmpty()) branch = it.branch;
        const queue::BaseOwner owner =
            queue::baseOwner(u.base, items, [&qdir](const QString& s) { return queue::loadStack(qdir, s); });
        f.onto = queue::prOnto(u.base, def, owner, baseFacts(root, branch, u.base, def, owner, &refs));
        const QString prBase = f.pr.baseRefName.isEmpty() ? f.onto.onto : f.pr.baseRefName;
        if (!u.prUrl.isEmpty())
            f.onlyBaseMerges = [&, prBase](const QString& from, const QString& head) { return onlyBaseMerges(root, from, head, prBase, cache); };
        const QString onPr = heads.heads.value(u.prBranch, refs.commits.value(QStringLiteral("refs/remotes/origin/") + u.prBranch));
        fixCommits(root, u, items, refs, onPr, &f);
        QJsonObject view = queue::integration(u, items, f);
        addCandidate(root, refs, heads, now, results, cache, view);
        out << view;
        // Look up what's due for a view that isn't settled: never for one
        // whose work is all merged.
        if (view.value(QStringLiteral("status")).toString() == QLatin1String("merged")) continue;
        headsWanted = true;
        if (next && !u.prUrl.isEmpty() && due(f.pr, now) && !next->prUrls.contains(u.prUrl)) next->prUrls << u.prUrl;
    }
    if (next) {
        next->heads = headsWanted && due(heads, now);
        const QMutexLocker lock(&cache.mutex);
        if (cache.inFlight.contains(root)) next->heads = false;
        next->prUrls.erase(std::remove_if(next->prUrls.begin(), next->prUrls.end(),
                                          [&](const QString& url) { return cache.inFlight.contains(prKey(root, url)); }),
                           next->prUrls.end());
    }
    return out;
}

QHash<QString, QJsonObject> overlapViews(const QString& root, const QList<queue::Item>& items, const QString& def, const Refs& refs,
                                         const QJsonArray& views, const queue::IsMerged& isMerged, IntegrationCache& cache) {
    QHash<QString, QString> in;  // where each accepted commit is (integration's items[].in)
    for (const QJsonValue& v : views)
        for (const QJsonValue& i : v.toObject().value(QStringLiteral("items")).toArray())
            in.insert(i.toObject().value(QStringLiteral("id")).toString(), i.toObject().value(QStringLiteral("in")).toString());
    auto commitOf = [&refs](const QString& branch) { return refs.commits.value(QStringLiteral("refs/heads/") + branch); };
    // Between two commits, so an answer kept never goes stale.
    auto changed = [&](const QString& base, const QString& head, QStringList* files) {
        const QString key = root + QLatin1Char('\n') + base + QLatin1Char('\n') + head;
        {
            const QMutexLocker lock(&cache.mutex);
            if (const auto i = cache.changed.constFind(key); i != cache.changed.cend()) {
                *files = *i;
                return true;
            }
        }
        const Git g = git(root, {QStringLiteral("diff"), QStringLiteral("--name-only"), QStringLiteral("--no-renames"),
                                 QStringLiteral("-z"), base + QStringLiteral("...") + head});
        if (!g.ok) return false;
        *files = g.out.split(QLatin1Char('\0'), Qt::SkipEmptyParts);
        const QMutexLocker lock(&cache.mutex);
        if (cache.changed.size() > kMaxChanged) cache.changed.clear();
        cache.changed.insert(key, *files);
        return true;
    };

    queue::OverlapFacts f;
    f.defaultBranch = def;
    for (const queue::Item& it : items) {
        const bool done = it.state == queue::State::Done;
        if (!done && !queue::started(it.state)) continue;
        if (done) {
            const QString where = in.value(it.id);
            const bool onPr = where == QLatin1String("on_pr") || where == QLatin1String("published");
            // Its branch deleted and on no open PR: you're done with it. Only
            // when git could list the branches at all.
            const bool gone = !refs.names.isEmpty() && !refs.local(it.branch) && !onPr;
            if (where == QLatin1String("merged") || gone || (!it.branch.isEmpty() && isMerged(it.branch))) {
                f.settled.insert(it.id);
                continue;
            }
        }
        queue::ItemChanges c;
        const QString head = done && !it.acceptedCommit.isEmpty() ? it.acceptedCommit : commitOf(it.branch);
        // Its own changes, as its review shows them: since it left its base
        // branch, wherever that is now; the commit it started from once
        // that branch is gone.
        QString base = commitOf(it.base.isEmpty() ? def : it.base);
        if (base.isEmpty()) base = it.baseCommit;
        if (head.isEmpty() || base.isEmpty()) {
            c.error = it.branch.isEmpty() ? QStringLiteral("it has no branch yet") : QStringLiteral("no commit of its branch or base");
        } else if (!changed(base, head, &c.files)) {
            c.error = QStringLiteral("git couldn't compare its branch with its base");
        } else {
            c.read = true;
        }
        if (!done && !it.worktree.isEmpty() && QFileInfo(it.worktree).isDir()) {
            const WorktreeStatus st = worktreeStatus(it.worktree, true);
            if (st.ok) {
                for (const QString& p : st.paths())
                    if (!c.files.contains(p)) c.files << p;
            } else if (c.read) {
                c.read = false;
                c.error = st.error.section(QLatin1Char('\n'), 0, 0);
            }
        }
        f.changes.insert(it.id, c);
    }
    return queue::overlaps(items, f);
}

}  // namespace daemonqueue

std::shared_ptr<IntegrationCache> DaemonServer::queueIntegrationCache() {
    if (!m_integration) m_integration = std::make_shared<IntegrationCache>();
    return m_integration;
}

// git can find a unit merged before GitHub says so (main pulled or fetched
// here), and a merged unit's PR is no longer watched. The folder watcher
// (queueWatch) announces refs that move as files; those it can't see (a
// reftable repository's) nothing else would tell the panels about.
void DaemonServer::queueViewsRead(const QString& root, const QJsonArray& views) {
    QueueRunner& run = m_queues[root];
    QHash<QString, QString>& last = run.viewStatus;
    const QString merged = QStringLiteral("merged");
    bool newlyMerged = false, other = false;
    const QJsonObject facts = m_overview.value(root).facts;
    for (const QJsonValue& v : views) {
        const QString unit = v.toObject().value(QStringLiteral("unit")).toString();
        if (unit.isEmpty()) continue;
        const QString status = v.toObject().value(QStringLiteral("status")).toString();
        const auto was = last.constFind(unit);
        if (status == merged && was != last.cend() && *was != merged) newlyMerged = true;
        last.insert(unit, status);
        // The list of every repository says what the card does: a Refresh, or
        // a branch moved where nothing saw it, may have changed that.
        const QJsonObject kept = facts.value(unit).toObject().value(QStringLiteral("view")).toObject();
        if (kept.isEmpty() || v.toObject().contains(QStringLiteral("pr"))) continue;
        const QJsonObject said = queue::nextStep(kept), now = queue::nextStep(v.toObject());
        for (const char* k : {"headline", "action", "expect_commit"})
            other = other || said.value(QLatin1String(k)) != now.value(QLatin1String(k));
    }
    // The watcher saw something: its own event is about to go out.
    const bool coming = run.folderDebounce && run.folderDebounce->isActive();
    if (newlyMerged || other) queueOverviewLook(root);
    if (newlyMerged && !coming) queueChanged(root);
}

void DaemonServer::queueIntegrationLookUp(const QString& root, const IntegrationLookups& what) {
    if (what.empty()) return;
    const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
    IntegrationLookups todo;
    QStringList keys;
    {
        const QMutexLocker lock(&cache->mutex);
        if (what.heads && !cache->inFlight.contains(root)) {
            todo.heads = true;
            keys << root;
        }
        for (const QString& url : what.prUrls.mid(0, kMaxPrLookups)) {
            if (cache->inFlight.contains(prKey(root, url))) continue;
            todo.prUrls << url;
            keys << prKey(root, url);
        }
        for (const QString& k : keys) cache->inFlight.insert(k);
    }
    if (todo.empty()) return;
    // The lookups hold the cache, not this server: one that outlives it
    // (a restart) finishes into a cache nothing reads any more.
    auto* watcher = new QFutureWatcher<bool>(this);
    connect(watcher, &QFutureWatcher<bool>::finished, this, [this, watcher, root]() {
        const bool changed = watcher->result();
        watcher->deleteLater();
        queuePrWatch(root);  // what it found may have others to ask about, or a merge to record
        if (!changed) return;
        queueOverviewLook(root);
        queueChanged(root);
        queueTick(root);  // a merge it found may release an after_mode: merged item
    });
    watcher->setFuture(QtConcurrent::run(lookupPool(), [cache, root, todo, keys]() {
        const bool changed = integrationLookUp(root, todo, *cache);
        const QMutexLocker lock(&cache->mutex);
        for (const QString& k : keys) cache->inFlight.remove(k);
        return changed;
    }));
}

}  // namespace cortlandd
