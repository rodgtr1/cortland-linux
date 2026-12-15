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

#include <QDateTime>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutexLocker>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <memory>
#include <optional>

namespace cortlandd {

using namespace daemonqueue;

namespace {

// Each lookup is bounded: git and gh give up after this long.
constexpr int kLookupTimeoutMs = 20000;
// And so is each round of them: at most this many PRs asked about at once.
constexpr int kMaxPrLookups = 8;
// Known ancestry answers kept per daemon, before they're forgotten.
constexpr int kMaxAncestry = 4096;

// Background lookups share two threads, whatever the number of repositories.
QThreadPool* lookupPool() {
    static QThreadPool* pool = [] {
        auto* p = new QThreadPool;
        p->setMaxThreadCount(2);
        return p;
    }();
    return pool;
}

QString prKey(const QString& root, const QString& url) { return root + QLatin1Char('\n') + url; }

QString lastLineOf(const QString& err, const QString& fallback) {
    const QString why = err.trimmed().split(QLatin1Char('\n')).last().trimmed();
    return why.isEmpty() ? fallback : why;
}

// Whether a lookup is due: never made, or older than fresh (an answer that
// failed waits as long before it's tried again). A merged PR's answer never
// changes once it says which commit it had, and which one merged it.
bool due(const queue::RemoteLook& l, qint64 now) { return !l.asked || now - l.at > queue::kIntegrationFreshMs; }
bool due(const queue::RemotePr& p, qint64 now) {
    if (p.ok && p.state == QLatin1String("MERGED") && !p.headRefOid.isEmpty() && !p.mergeCommit.isEmpty()) return false;
    return due(static_cast<const queue::RemoteLook&>(p), now);
}

}  // namespace

namespace daemonqueue {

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
        const QMutexLocker lock(&cache.mutex);
        const queue::RemoteHeads old = cache.heads.value(root);
        changed = changed || !old.asked || old.ok != h.ok || old.heads != h.heads || old.error != h.error;
        cache.heads.insert(root, h);
    }
    for (const QString& url : what.prUrls.mid(0, kMaxPrLookups)) {
        const Git v = gh(root,
                         {QStringLiteral("pr"), QStringLiteral("view"), url, QStringLiteral("--json"),
                          QStringLiteral("url,number,state,headRefName,headRefOid,baseRefName,isCrossRepository,mergeCommit")},
                         kLookupTimeoutMs);
        const qint64 at = QDateTime::currentMSecsSinceEpoch();
        queue::RemotePr p;
        if (v.ok) {
            p = queue::remotePrFromJson(v.out.toUtf8(), at);
        } else {
            p.asked = true;
            p.at = at;
            const QString why = queue::ghFailure(v.err.trimmed().isEmpty() ? v.out : v.err);
            p.error = QStringLiteral("gh couldn't look it up: %1").arg(why.isEmpty() ? QStringLiteral("gh failed") : why);
        }
        const QMutexLocker lock(&cache.mutex);
        const queue::RemotePr old = cache.prs.value(prKey(root, url));
        changed = changed || !old.asked || old.ok != p.ok || old.error != p.error || old.state != p.state ||
                  old.headRefOid != p.headRefOid || old.headRefName != p.headRefName ||
                  old.baseRefName != p.baseRefName || old.url != p.url || old.number != p.number ||
                  old.mergeCommit != p.mergeCommit || old.crossRepository != p.crossRepository;
        cache.prs.insert(prKey(root, url), p);
    }
    return changed;
}

QString branchCommit(const QString& root, const QString& ref) {
    const Git g = git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                             ref + QStringLiteral("^{commit}")});
    return g.ok ? g.out.trimmed() : QString();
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
            const QMutexLocker lock(&cache.mutex);
            f.pr = cache.prs.value(prKey(root, u.prUrl));
        }
        // Where Open PR would aim, from git's record of origin (no network).
        QString branch;
        for (const QString& id : u.order)
            for (const queue::Item& it : items)
                if (it.id == id && it.state == queue::State::Done && !it.branch.isEmpty()) branch = it.branch;
        const queue::BaseOwner owner =
            queue::baseOwner(u.base, items, [&qdir](const QString& s) { return queue::loadStack(qdir, s); });
        f.onto = queue::prOnto(u.base, def, owner, baseFacts(root, branch, u.base, def, owner, &refs));
        const QJsonObject view = queue::integration(u, items, f);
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

}  // namespace daemonqueue

std::shared_ptr<IntegrationCache> DaemonServer::queueIntegrationCache() {
    if (!m_integration) m_integration = std::make_shared<IntegrationCache>();
    return m_integration;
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
        if (!changed) return;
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
