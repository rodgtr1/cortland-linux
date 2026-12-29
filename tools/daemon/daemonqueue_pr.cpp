// Open PRs (docs/queue.md, "While a PR is open"): cortlandd asks GitHub about
// each repository's open Queue PRs by itself until they merge, in one round
// per repository at a time: under a minute apart while a check is pending,
// about 5 minutes otherwise, and not at all with no PR open. No agent is
// involved. Many repositories take turns (queuePrWatchSoon). What it finds is what the integration view goes by; a PR that
// merged takes its card with it. It never pushes, merges or starts a repair.

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "config.h"
#include "queue.h"

#include <QDateTime>
#include <QFutureWatcher>
#include <QMutexLocker>
#include <QStandardPaths>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

namespace cortlandd {

using namespace daemonqueue;

namespace {

// Coming back to a window asks about PRs whose answer is older than this.
constexpr qint64 kActivatedOlderThanMs = 15 * 1000;
// PRs due this soon are asked about along with one that's due now.
constexpr qint64 kTogetherMs = 10 * 1000;
// From one repository's round to the next one's, when many are to be asked.
constexpr qint64 kSpreadMs = 2000;

struct Watched {
    QString unit, url;
    bool ready = false;  // with a card, so one that goes when it's merged
};

// The units whose PR is still to be watched: not one whose card you closed,
// or whose branch is in the default branch here.
// With no PR recorded, no git is run either. `defOut`: the default branch, once needed.
QList<Watched> watchedUnits(const QString& root, const QList<queue::Item>& items, QString* defOut) {
    const QString qdir = queue::queueDir(root);
    QList<Watched> out;
    QSet<QString> seen;
    QString& def = *defOut;
    auto needDef = [&] { if (def.isEmpty()) def = defaultBranch(root); };
    for (const queue::Item& it : items) {
        Watched w;
        queue::StackReady rd;
        if (!it.stack.isEmpty()) {
            if (seen.contains(it.stack)) continue;
            seen.insert(it.stack);
            const auto st = queue::loadStack(qdir, it.stack);
            if (!st || st->prUrl.isEmpty()) continue;
            w = {st->id, st->prUrl};
            needDef();
            rd = queue::stackReady(*st, items, def);
        } else {
            if (!it.fixOf.isEmpty() || it.prUrl.isEmpty() || it.state == queue::State::Dropped) continue;
            w = {it.id, it.prUrl};
            needDef();
            rd = queue::looseReady(it, items, def);
        }
        if (rd.ready && (rd.dismissed || merged(root, rd.branch, def))) continue;
        w.ready = rd.ready;
        out << w;
    }
    return out;
}

}  // namespace

namespace daemonqueue {

PrRound prRound(const QString& root, qint64 olderThanMs, IntegrationCache& cache) {
    PrRound out;
    if (QStandardPaths::findExecutable(QStringLiteral("gh")).isEmpty()) return out;
    const QList<queue::Item> items = queue::loadItems(queue::queueDir(root));
    const QList<Watched> watched = watchedUnits(root, items, &out.def);
    if (watched.isEmpty()) return out;
    auto clock = [] { return QDateTime::currentMSecsSinceEpoch(); };
    const qint64 started = clock();

    // Twice at most: a PR the first pass found merged may have moved the
    // target under the others, so they and origin are asked again.
    for (int pass = 0; pass < 2; ++pass) {
        IntegrationLookups todo;
        {
            const QMutexLocker lock(&cache.mutex);
            const qint64 now = clock(), mergedAt = cache.prMergedAt.value(root);
            for (const Watched& w : watched) {
                const QString key = prKey(root, w.url);
                const queue::RemotePr p = cache.prs.value(key);
                if (settled(p) || cache.inFlight.contains(key) || todo.prUrls.contains(w.url)) continue;
                const bool asked = olderThanMs >= 0 && p.at < started && now - p.at >= olderThanMs;
                const bool isDue = now + qint64(double(kTogetherMs) * cache.prPace) >= p.dueAt;
                // A closed one only when you come back or ask: it may be open again.
                if (!p.asked || asked || (p.open() && p.at < mergedAt) || ((p.open() || !p.ok) && isDue)) todo.prUrls << w.url;
            }
            const queue::RemoteHeads h = cache.heads.value(root);
            todo.heads = (!todo.prUrls.isEmpty() || (h.asked && h.at < mergedAt)) && !cache.inFlight.contains(root);
            if (todo.heads) cache.inFlight.insert(root);
            for (const QString& url : std::as_const(todo.prUrls)) cache.inFlight.insert(prKey(root, url));
        }
        if (todo.empty()) break;
        for (qsizetype i = 0; i == 0 || i < todo.prUrls.size(); i += kMaxPrLookups)
            if (integrationLookUp(root, {i == 0 && todo.heads, todo.prUrls.mid(i, kMaxPrLookups)}, cache)) out.changed = true;
        const QMutexLocker lock(&cache.mutex);
        if (todo.heads) cache.inFlight.remove(root);
        for (const QString& url : std::as_const(todo.prUrls)) cache.inFlight.remove(prKey(root, url));
    }

    QHash<QString, QString> targets;  // each open PR's base → its commit on origin
    bool anyMerged = false;
    {
        const QMutexLocker lock(&cache.mutex);
        const queue::RemoteHeads heads = cache.heads.value(root);
        const qint64 now = clock(), soonest = now + qMax<qint64>(50, qint64(2000 * cache.prPace));
        for (const Watched& w : watched) {
            const queue::RemotePr p = cache.prs.value(prKey(root, w.url));
            const QString onto = heads.ok ? heads.heads.value(p.baseRefName) : QString();
            if (p.ok && p.state == QLatin1String("MERGED")) {
                anyMerged = true;
                // Refresh origin/<base> so stacked children see the parent's
                // merge even before the user runs `git pull` locally.
                if (!p.baseRefName.isEmpty() && !onto.isEmpty()) targets.insert(p.baseRefName, onto);
            }
            if (p.asked && p.ok && !p.open()) continue;
            const qint64 next = qMax(soonest, p.dueAt);
            if (!out.nextMs || next < out.nextMs) out.nextMs = next;
            if (p.open() && !onto.isEmpty()) targets.insert(p.baseRefName, onto);
        }
    }
    for (auto t = targets.cbegin(); t != targets.cend(); ++t) {
        bool moved = false;
        fetchTarget(root, t.key(), t.value(), &moved);
        if (moved) out.changed = true;
    }
    if (!anyMerged) return out;
    for (const Watched& w : watched) {
        if (!w.ready) continue;
        {
            const QMutexLocker lock(&cache.mutex);
            if (cache.prs.value(prKey(root, w.url)).state != QLatin1String("MERGED")) continue;
        }
        const QJsonObject v = integrationViews(root, items, out.def, nullptr, cache, w.unit, false, nullptr).at(0).toObject();
        if (v.value(QStringLiteral("status")).toString() == QLatin1String("merged"))
            out.merged.insert(w.unit, v.value(QStringLiteral("accepted")).toObject().value(QStringLiteral("commit")).toString());
    }
    return out;
}

}  // namespace daemonqueue

void DaemonServer::setPrPaceForTest(double pace) {
    const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
    const QMutexLocker lock(&cache->mutex);
    cache->prPace = pace;
}

void DaemonServer::queuePrWatch(const QString& root, qint64 olderThanMs) {
    if (!m_config || !m_config->queueEnabled()) return;
    {
        const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
        const QMutexLocker lock(&cache->mutex);
        if (cache->prPace <= 0) return;
    }
    PrWatch& w = m_prWatch[root];
    if (w.working) {
        w.again = true;
        if (olderThanMs >= 0) w.againOlderThan = w.againOlderThan < 0 ? olderThanMs : qMin(olderThanMs, w.againOlderThan);
        return;
    }
    w.working = true;
    auto* watcher = new QFutureWatcher<PrRound>(this);
    connect(watcher, &QFutureWatcher<PrRound>::finished, this, [this, watcher, root] {
        const PrRound round = watcher->result();
        watcher->deleteLater();
        PrWatch& w = m_prWatch[root];
        w.working = false;
        w.nextMs = round.nextMs;
        for (auto m = round.merged.cbegin(); m != round.merged.cend(); ++m) queuePrMerged(root, round.def, m.key(), m.value());
        queueOverviewSeen(root);
        if (round.changed || !round.merged.isEmpty()) {
            queueOverviewLook(root);
            queueChanged(root);
            // A merge may release an after_mode: merged item. A repository
            // that's only on the list has no runner, and isn't given one.
            if (m_queues.contains(root)) queueTick(root);
        }
        if (w.again) {
            w.again = false;
            queuePrWatch(root, std::exchange(w.againOlderThan, -1));
        }
        queuePrSchedule();
    });
    watcher->setFuture(QtConcurrent::run(lookupPool(), [root, olderThanMs, cache = queueIntegrationCache()] {
        return prRound(root, olderThanMs, *cache);
    }));
}

void DaemonServer::queuePrWatchSoon(const QString& root, qint64 olderThanMs) {
    PrWatch& w = m_prWatch[root];
    if (w.working) return queuePrWatch(root, olderThanMs);  // once it's done
    if (olderThanMs >= 0) w.lineOlderThan = w.lineOlderThan < 0 ? olderThanMs : qMin(olderThanMs, w.lineOlderThan);
    if (!w.inLine) m_prLine << root;
    w.inLine = true;
    queuePrWatchNext();
}

void DaemonServer::queuePrWatchNext() {
    if (!m_prLineTimer) {
        m_prLineTimer = new QTimer(this);
        m_prLineTimer->setSingleShot(true);
        connect(m_prLineTimer, &QTimer::timeout, this, &DaemonServer::queuePrWatchNext);
    }
    if (m_prLineTimer->isActive() || m_prLine.isEmpty()) return;
    double pace = 1;
    {
        const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
        const QMutexLocker lock(&cache->mutex);
        pace = cache->prPace;
    }
    m_prLineTimer->start(int(double(kSpreadMs) * pace));
    const QString root = m_prLine.takeFirst();
    PrWatch& w = m_prWatch[root];
    w.inLine = false;
    queuePrWatch(root, std::exchange(w.lineOlderThan, -1));
}

void DaemonServer::queuePrWatchAll() {
    // Those in use first, then those only on the list with a PR open.
    QStringList roots = m_queues.keys();
    for (auto w = m_prWatch.cbegin(); w != m_prWatch.cend(); ++w)
        if (w->nextMs && !m_queues.contains(w.key())) roots << w.key();
    for (const QString& root : std::as_const(roots)) queuePrWatchSoon(root, kActivatedOlderThanMs);
}

void DaemonServer::queuePrSchedule() {
    qint64 next = 0;
    for (const PrWatch& w : std::as_const(m_prWatch))
        if (!w.working && !w.inLine && w.nextMs && (!next || w.nextMs < next)) next = w.nextMs;
    if (!m_prClock) {
        m_prClock = new QTimer(this);
        m_prClock->setSingleShot(true);
        connect(m_prClock, &QTimer::timeout, this, [this] {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            const QStringList roots = m_prWatch.keys();
            for (const QString& root : roots)
                if (const PrWatch w = m_prWatch.value(root); !w.working && !w.inLine && w.nextMs && w.nextMs <= now) queuePrWatchSoon(root);
            queuePrSchedule();
        });
    }
    if (!next) return m_prClock->stop();
    m_prClock->start(int(qMax<qint64>(10, next - QDateTime::currentMSecsSinceEpoch())));
}

void DaemonServer::queuePrMerged(const QString& root, const QString& def, const QString& unit, const QString& commit) {
    const QString qdir = queue::queueDir(root);
    const QList<queue::Item> items = queue::loadItems(qdir);
    QString error;
    if (queue::isStackId(unit)) {
        auto st = queue::loadStack(qdir, unit);
        if (!st) return;
        const queue::StackReady rd = queue::stackReady(*st, items, def);
        if (!rd.ready || rd.dismissed || rd.commit != commit) return;  // something was added meanwhile
        st->dismissed = rd.branch;
        queue::saveStack(qdir, *st, &error);
    } else {
        auto it = queue::loadItem(qdir, unit);
        if (!it) return;
        const queue::StackReady rd = queue::looseReady(*it, items, def);
        if (!rd.ready || rd.dismissed || rd.commit != commit) return;
        it->prDismissed = rd.branch;
        it->prDismissedCommit = rd.commit;
        queue::saveItem(qdir, *it, &error);
    }
    if (m_queues.contains(root)) queueWatchFixes(root);
    if (error.isEmpty()) qInfo("queue %s: %s's PR was merged: its card is done", qPrintable(root), qPrintable(unit));
    else qWarning("queue %s: %s's merged PR wasn't recorded: %s", qPrintable(root), qPrintable(unit), qPrintable(error));
}

}  // namespace cortlandd
