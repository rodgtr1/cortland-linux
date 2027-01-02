// The queue's runner (docs/queue.md): the folder watcher, starting items,
// ending a run, what workers send their lead, workers gone without a word,
// checks, and accept and send back. Split from daemonqueue.cpp; the shared
// helpers are in daemonqueue_p.h.

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "agentmail.h"
#include "agytrust.h"
#include "agentstate.h"
#include "config.h"
#include "headlessvt.h"
#include "ptyprocess.h"
#include "ipcserver.h"
#include "panenames.h"
#include "sandbox.h"
#include "queue.h"
#include "taskboard.h"
#include "verify.h"
#include "worktrees.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QHash>
#include <QMutex>
#include <QPointer>
#include <QCryptographicHash>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <optional>

namespace cortlandd {

using namespace daemonqueue;

// --- The folder watcher -------------------------------------------------------------

QFileSystemWatcher* DaemonServer::queueWatcher() {
    if (!m_queueWatcher) {
        m_queueWatcher = new QFileSystemWatcher(this);
        auto changed = [this](const QString& path) {
            // The item file, queue folder, or git refs: either way, its repository's queue.
            for (auto it = m_queues.begin(); it != m_queues.end(); ++it) {
                const QString qdir = queue::queueDir(it.key());
                const QString gdir = QDir(it.key()).filePath(QStringLiteral(".git"));
                const bool inQueue = path == qdir || path.startsWith(qdir + QLatin1Char('/'));
                const bool inGit = path == gdir || path.startsWith(gdir + QLatin1Char('/'));
                if (!inQueue && !inGit) continue;
                if (inGit) queueOverviewLook(it.key());  // a branch moved: something may be merged
                if (it->folderDebounce) it->folderDebounce->start();
                return;
            }
            // Or one only on the list of those with open work.
            for (auto it = m_overview.cbegin(); it != m_overview.cend(); ++it) {
                const QString qdir = queue::queueDir(it.key());
                if (path != qdir && !path.startsWith(qdir + QLatin1Char('/'))) continue;
                queueOverviewTouch(it.key(), true);
                return;
            }
        };
        connect(m_queueWatcher, &QFileSystemWatcher::directoryChanged, this, changed);
        connect(m_queueWatcher, &QFileSystemWatcher::fileChanged, this, changed);
    }
    return m_queueWatcher;
}

void DaemonServer::queueWatch(const QString& root) {
    queueWatcher();
    QueueRunner& run = m_queues[root];
    run.root = root;
    // Timeouts of items that run (again, after a restart).
    if (!m_queueClock) {
        m_queueClock = new QTimer(this);
        m_queueClock->setInterval(5000);
        connect(m_queueClock, &QTimer::timeout, this, [this] { queueCheckLimits(); });
    }
    if (!m_queueClock->isActive()) m_queueClock->start();
    if (!run.folderDebounce) {
        run.folderDebounce = new QTimer(this);
        run.folderDebounce->setSingleShot(true);
        run.folderDebounce->setInterval(kQueueFolderDebounceMs);
        connect(run.folderDebounce, &QTimer::timeout, this, [this, root] { queueFolderChanged(root); });
    }
    const QString qdir = queue::queueDir(root);
    // The folder is the queue's own: made here so files dropped in later are seen.
    // Not in a repository that was deleted or moved: that would bring its folder back.
    if (!QFileInfo(qdir).isDir() && QFileInfo(root).isDir()) QDir().mkpath(qdir);
    QStringList want{qdir};
    for (const QFileInfo& f : QDir(qdir).entryInfoList({QStringLiteral("*.md")}, QDir::Files))
        want << f.absoluteFilePath();
    // Watch git refs so a manual `git merge` / `git push` / `git branch -d`
    // in a terminal refreshes Ready-for-PR cards right away.
    const QString gdir = QDir(root).filePath(QStringLiteral(".git"));
    for (const QString& refPath : {gdir + QStringLiteral("/refs/heads"),
                                   gdir + QStringLiteral("/refs/remotes/origin"),
                                   gdir + QStringLiteral("/packed-refs")}) {
        if (QFileInfo::exists(refPath)) want << refPath;
    }
    const QStringList have = m_queueWatcher->files() + m_queueWatcher->directories();
    QStringList add;
    for (const QString& p : want)
        if (!have.contains(p)) add << p;
    if (!add.isEmpty()) m_queueWatcher->addPaths(add);
    queueFixWatchNext(root);  // it stops while the queue is off
    queueRestoreRunner(root);
    if (!run.reviewsRecovered) {
        run.reviewsRecovered = true;
        queueOverviewTouch(root, true);  // read for the first time: on the list if something is open
        queueReadLed(root);
        QTimer::singleShot(0, this, [this, root] {
            queueRecoverReviews(root);
            queueWatchFixes(root);
            // Its runner was on before a restart: once what was under way is
            // recovered, ready items go on.
            queueTick(root);
            // PRs opened before this cortlandd, once it has settled.
            QTimer::singleShot(2000, this, [this, root] { queuePrWatchSoon(root); });
        });
    }
    queuePrune(root);
}

void DaemonServer::queueSaveRunner(const QString& root) {
    const QueueRunner& run = m_queues[root];
    QString error;
    if (!queue::saveRunner(queue::queueDir(root), {run.on, run.paused}, &error))
        qWarning("queue %s: the runner's state wasn't saved: %s", qPrintable(root), qPrintable(error));
    if (!queue::RunnerStore().setStarted(root, m_socketPath, run.on, &error))
        qWarning("queue %s: the runner's state wasn't saved: %s", qPrintable(root), qPrintable(error));
}

void DaemonServer::queueRestoreRunner(const QString& root) {
    QueueRunner& run = m_queues[root];
    if (run.restored) return;
    run.restored = true;
    const queue::RunnerState was = queue::loadRunner(queue::queueDir(root));
    run.paused = was.paused;
    run.on = was.on && queue::RunnerStore().isStarted(root, m_socketPath);
    if (run.on) qInfo("queue %s: its runner was on when Cortland stopped: it goes on", qPrintable(root));
}

void DaemonServer::queuePrune(const QString& root) {
    if (!m_config || !m_config->queueEnabled()) return;
    const int days = m_config->queueRetainDays();
    if (days <= 0) return;
    QueueRunner& run = m_queues[root];
    // At most once an hour per repository: the folder watcher calls here on every change.
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (run.prunedMs && nowMs - run.prunedMs < kQueuePruneEveryMs) return;
    run.prunedMs = nowMs;
    const QString qdir = queue::queueDir(root);
    inBackground(
        this,
        [qdir, days]() {
            QStringList errors;
            const queue::Prunable gone = queue::pruneQueue(qdir, QDateTime::currentDateTimeUtc(), days, &errors);
            return std::make_pair(gone, errors);
        },
        [this, root, days](const std::pair<queue::Prunable, QStringList>& res) {
            const queue::Prunable& gone = res.first;
            for (const QString& e : res.second) qWarning("queue %s: retention: %s", qPrintable(root), qPrintable(e));
            if (gone.items.isEmpty()) return;
            qInfo("queue %s: removed %lld finished item(s) older than %d days (%s)%s", qPrintable(root),
                  qint64(gone.items.size()), days, qPrintable(gone.items.join(QLatin1Char(' '))),
                  gone.stacks.isEmpty() ? "" : qPrintable(QStringLiteral(", stacks ") + gone.stacks.join(QLatin1Char(' '))));
            queueChanged(root);
        });
}

void DaemonServer::queueRecoverReviews(const QString& root) {
    const QString qdir = queue::queueDir(root);
    // Items an earlier cortlandd left checking: their checks (and any permit
    // they held) went with it. They're asked for again, oldest report first,
    // and wait their turn like any other; a worker gone meanwhile makes it
    // yours ("checks couldn't run"), never a result from before.
    if (QueueRunner& q = m_queues[root]; !q.checksRecovered) {
        q.checksRecovered = true;
        // Their comparisons with the base went too: what they left is removed.
        queueBaselineSweep(root);
        queueCandidateSweep(root);
        QList<queue::Item> left;
        for (const queue::Item& it : queue::loadItems(qdir))
            if (it.state == queue::State::Checking && !q.checking.contains(it.id)) left << it;
        std::stable_sort(left.begin(), left.end(),
                         [](const queue::Item& a, const queue::Item& b) { return a.reported < b.reported; });
        for (const queue::Item& it : std::as_const(left)) {
            qInfo("queue %s: %s was checking when Cortland stopped: its checks run again", qPrintable(root),
                  qPrintable(it.id));
            queueRunChecks(root, it.id);
        }
    }
    // Workers whose session didn't outlive the last cortlandd: review.
    queueSweepGoneWorkers(root);
    for (queue::Item& it : queue::loadItems(qdir)) {
        if (!queue::reviewing(it)) continue;
        // Its reviewer was still starting when Cortland stopped: start it now
        // (or, if it can't start, it's yours). One starting now is this cortlandd's.
        if (!queue::reviewerStarted(it)) {
            const QDateTime pending = QDateTime::fromString(it.reviewPending, Qt::ISODateWithMs);
            if (!(pending.isValid() && pending.toMSecsSinceEpoch() >= m_queueSinceMs) &&
                !m_queues[root].reviewStarting.contains(it.id))
                queueStartPendingReview(root, it.id);
            continue;
        }
    }
    // Reviewers from before this cortlandd that aren't live: replaced, or yours.
    queueSweepGoneReviewers(root);
    // A question or verdict asked of a lead before this cortlandd, whose pane is gone:
    // yours. (One whose lead is still open waits on lead_timeout.)
    for (queue::Item& it : queue::loadItems(qdir)) {
        if (!queue::leadHas(it)) continue;
        const QDateTime asked = QDateTime::fromString(it.leadAsked, Qt::ISODateWithMs);
        if (asked.isValid() && asked.toMSecsSinceEpoch() >= m_queueSinceMs) continue;
        const DaemonSession* lead = findSessionByPaneId(queue::leadOf(it));
        if (lead && !lead->exited) continue;
        queueLeadFallback(root, it, QStringLiteral("The lead stopped: Cortland restarted before it answered"),
                          QStringLiteral("fallback"), QStringLiteral("Cortland"));
    }
}

void DaemonServer::queueLoadTaskRoots() {
    if (!m_config || !m_config->queueEnabled()) return;
    queueOverviewLoad();
    QStringList roots;
    for (const taskboard::Task& t : std::as_const(m_tasks))
        if (const QString root = queueRootOf(t.leadPane); !t.done && !root.isEmpty() && !roots.contains(root)) roots << root;
    for (const QString& root : queue::RunnerStore().roots(m_socketPath))
        if (!roots.contains(root)) roots << root;
    for (const QString& root : std::as_const(roots))
        if (!m_queues.contains(root) && QFileInfo(queue::queueDir(root)).isDir()) queueWatch(root);
}

void DaemonServer::queueFolderChanged(const QString& root) {
    if (!m_config || !m_config->queueEnabled()) return;
    // The repository was deleted or moved.
    if (!QFileInfo(root).isDir()) return queueChanged(root);
    const QString qdir = queue::queueDir(root);
    QueueRunner& run = m_queues[root];
    // Adopt dropped files: an id, a rename to <id>.md, draft unless they say
    // ready (and may be). A stack plan becomes its stack. "+ Add"'s template
    // waits until it's been edited.
    QJsonArray renamed;
    bool notSaved = false;
    const QString repoName = QFileInfo(root).fileName();
    for (const QFileInfo& f : QDir(qdir).entryInfoList({QStringLiteral("*.md")}, QDir::Files, QDir::Name)) {
        if (!queue::isDroppedFile(f.fileName())) continue;
        const QString path = f.absoluteFilePath();
        // Still being written (or saved empty): the next change brings it back.
        if (f.size() == 0) continue;
        const QString text = readText(path);
        if (queue::isUnchangedTemplate(text, repoName)) {
            run.dropErrors.remove(f.fileName());
            continue;
        }
        const QJsonObject res = queueAdd(root, {{QStringLiteral("text"), queue::withoutTemplateNote(text)}}, false, true);
        if (!res.value(QStringLiteral("ok")).toBool()) {
            run.dropErrors.insert(f.fileName(), res.value(QStringLiteral("error")).toString());
            notSaved |= res.value(QStringLiteral("not_saved")).toBool();
            continue;
        }
        run.dropErrors.remove(f.fileName());
        QFile::remove(path);
        const QJsonObject out = res.value(QStringLiteral("result")).toObject();
        QJsonObject entry{{QStringLiteral("from"), path}};
        if (out.contains(QStringLiteral("id"))) {
            entry[QStringLiteral("to")] = out.value(QStringLiteral("file")).toString();
            entry[QStringLiteral("id")] = out.value(QStringLiteral("id")).toString();
        } else {
            const QString first = out.value(QStringLiteral("items")).toArray().first().toString();
            entry[QStringLiteral("to")] = queue::itemPath(qdir, first);
            entry[QStringLiteral("id")] = first;
            entry[QStringLiteral("stack")] = out.value(QStringLiteral("stack")).toString();
        }
        renamed << entry;
    }
    // A save that failed made and removed a file here, which the watcher
    // reports: that's the next try, but not four times a second.
    if (run.folderDebounce) run.folderDebounce->setInterval(notSaved ? kQueueSaveRetryMs : kQueueFolderDebounceMs);
    // Forget errors for files that are gone.
    for (auto it = run.dropErrors.begin(); it != run.dropErrors.end();) {
        if (QFileInfo::exists(QDir(qdir).filePath(it.key()))) ++it;
        else it = run.dropErrors.erase(it);
    }
    queueWatch(root);  // new files, and files an atomic save replaced
    // An edit may have made something startable.
    queueTick(root);
    queueChanged(root, renamed);
}

void DaemonServer::queueChanged(const QString& root, const QJsonArray& renamed, const QJsonObject& needs) {
    QJsonObject ev{{QStringLiteral("kind"), QStringLiteral("queue")}, {QStringLiteral("root"), root}};
    if (!renamed.isEmpty()) ev[QStringLiteral("renamed")] = renamed;
    if (!needs.isEmpty()) ev[QStringLiteral("needs")] = needs;
    queueOverviewTouch(root);
    // An open PR's next step goes by its items, its fix and its push too.
    if (const auto s = m_overview.constFind(root); s != m_overview.cend() && s->entry.contains(QStringLiteral("prs")))
        queueOverviewLook(root);
    pushStateEvent(ev);
    queueReadLed(root);
    // The public events stream (§4.3): live only, never in a backlog.
    if (m_subscribers.isEmpty()) return;
    QJsonObject pub{{QStringLiteral("type"), QStringLiteral("queue")},
                    {QStringLiteral("root"), root},
                    {QStringLiteral("repo"), QFileInfo(root).fileName()}};
    if (!needs.isEmpty()) pub[QStringLiteral("needs")] = needs;
    pub[QStringLiteral("at")] = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
    broadcastIpcEvent(pub);
}

void DaemonServer::queueNeedsYou(const QString& root, const queue::Item& item, const QString& paneId,
                                 const QString& kind, const QString& reason) {
    QJsonObject needs{{QStringLiteral("id"), item.id},
                      {QStringLiteral("title"), item.title},
                      {QStringLiteral("state"), queue::stateName(item.state)},
                      {QStringLiteral("reason"), reason.isEmpty() ? item.reason : reason},
                      {QStringLiteral("repo"), QFileInfo(root).fileName()}};
    if (!kind.isEmpty()) needs[QStringLiteral("kind")] = kind;
    else if (const QString k = queue::blockedKind(item); !k.isEmpty()) needs[QStringLiteral("kind")] = k;
    if (!paneId.isEmpty()) needs[QStringLiteral("pane")] = paneId;
    queueChanged(root, {}, needs);
}

// --- Starting items ---------------------------------------------------------------

namespace {

// What of `picked` (an item's dependencies, as it was picked on them) is no
// longer so in the queue's files: retried, dropped, sent back, reported again,
// updated or accepted elsewhere since. Empty when nothing is. Files only, so
// it may run on the event loop; `merged` mode's merges aren't asked again.
QString depsMoved(const QString& qdir, const queue::Item& item, const QList<queue::Item>& picked) {
    QHash<QString, queue::Item> now;
    for (const queue::Item& d : picked) {
        const auto cur = queue::loadItem(qdir, d.id);
        if (!cur || !queue::sameRevision(d, *cur)) return QStringLiteral("%1 changed since it was picked").arg(d.id);
        now.insert(d.id, *cur);
    }
    const queue::Lookup lookup = [&now](const QString& id) {
        const auto i = now.constFind(id);
        return i == now.cend() ? nullptr : &*i;
    };
    QString why;
    return queue::depsMet(item, lookup, &why, [](const queue::Item&) { return queue::Landing{true, {}}; }) ? QString() : why;
}

// The item itself, as it was picked: still ready, after the same items.
bool stillPicked(const QString& qdir, const queue::Item& item) {
    const auto now = queue::loadItem(qdir, item.id);
    return now && now->state == queue::State::Ready && now->after == item.after && now->afterMode == item.afterMode;
}

// The launch boundary (docs/queue.md, "Before it starts"), off the event
// loop, just before the item's branch is made: its dependencies and its base
// worked out again from the files and git as they are now. Empty when they're
// what it was picked on, else what moved.
QString launchMoved(const QString& root, const queue::Item& item, const queue::Base& base, const QList<queue::Item>& deps,
                    IntegrationCache& cache) {
    const QString qdir = queue::queueDir(root);
    if (!stillPicked(qdir, item)) return QStringLiteral("%1 changed since it was picked").arg(item.id);
    if (const QString why = depsMoved(qdir, item, deps); !why.isEmpty()) return why;
    const QList<queue::Item> items = queue::loadItems(qdir);
    const QString def = defaultBranch(root);
    const queue::Tip tip = tipsOf(root);
    const QString target = tip(def);
    QHash<QString, const queue::Item*> byId;
    for (const queue::Item& it : items) byId.insert(it.id, &it);
    queue::Base now;
    QString why;
    if (!queue::canStart(item, [&](const QString& id) { return byId.value(id); },
                         [&](const QString& b) { return merged(root, b, target); }, def,
                         landedCheck(root, items, def, target, cache, false, nullptr), tip, &now, &why))
        return why;
    if (now.branch != base.branch) return QStringLiteral("its base is %1 now, not %2").arg(now.branch, base.branch);
    if (now.commit != base.commit)
        return QStringLiteral("%1 moved from %2 to %3").arg(base.branch, base.commit.left(7), now.commit.left(7));
    return {};
}

}  // namespace

void DaemonServer::queueTick(const QString& root) {
    QueueRunner& run = m_queues[root];
    run.root = root;
    queuePrune(root);  // hourly at most
    if (!run.on) return;
    if (run.ticking) {
        run.tickAgain = true;
        return;
    }
    run.ticking = true;
    run.tickAgain = false;
    const int max = m_config ? m_config->queueMaxRunning() : 2;
    const QSet<QString> starting = run.starting;
    // Checking items whose checks wait for their permit hold no slot.
    const QSet<QString> waitingChecks = gateWaitingItems(root);
    const QSet<QString> updating = run.updating;
    struct Next {
        queue::Pick pick;
        queue::Item item;
        QString branch;
        QStringList reports;  // for each of item.after: its report
        QList<queue::Item> deps;
        IntegrationLookups lookups;  // the PRs that say whether a dependency was squashed in
        bool mergeWaits = false;     // a ready item waits on a merge or a moved branch: the clock looks again
        bool gitWaits = false;       // on a moved branch
        QString error;
    };
    inBackground(
        this,
        [root, max, starting, waitingChecks, updating, cache = queueIntegrationCache()]() -> Next {
            Next n;
            const QString qdir = queue::queueDir(root);
            QList<queue::Item> items = queue::loadItems(qdir);
            // Being started already: holding a slot, and not to be picked again.
            for (queue::Item& it : items)
                if (starting.contains(it.id)) it.state = queue::State::Running;
            // Being updated onto its base: its branch is being rewritten, and
            // its checks run next. Nothing starts from it, and it takes no slot.
            for (queue::Item& it : items)
                if (updating.contains(it.id) && it.state == queue::State::Review) it.state = queue::State::Checking;
            const QString def = defaultBranch(root);
            if (def.isEmpty()) {
                n.error = QStringLiteral("Can't tell this repository's default branch");
                return n;
            }
            // One commit of the default branch, read first: what's in it is
            // checked, and a worker on that branch starts from it.
            const queue::Tip tip = tipsOf(root);
            const QString target = tip(def);
            QHash<QString, bool> mergedCache;
            n.pick = queue::pickNext(
                items, max,
                [&](const QString& b) {
                    if (!mergedCache.contains(b)) mergedCache.insert(b, merged(root, b, target));
                    return mergedCache.value(b);
                },
                def, waitingChecks + updating, landedCheck(root, items, def, target, *cache, false, &n.lookups), tip);
            for (const queue::Item& it : items)
                if (queue::waitsForMerge(it) && it.id != n.pick.id) n.mergeWaits = true;
            // Everything it's after is there, so only git holds it (its base
            // moved, is gone, or waits on a merge).
            const queue::Lookup byId = [&](const QString& id) -> const queue::Item* {
                for (const queue::Item& it : items)
                    if (it.id == id) return &it;
                return nullptr;
            };
            const bool slotFree = queue::slotsHeld(items, waitingChecks + updating) < max;
            for (const queue::Item& it : items)
                if (slotFree && it.afterMode != queue::AfterMode::Merged && !it.after.isEmpty() && n.pick.waiting.contains(it.id) &&
                    queue::depsMet(it, byId))
                    n.gitWaits = n.mergeWaits = true;
            if (n.pick.id.isEmpty()) return n;
            for (const queue::Item& it : items)
                if (it.id == n.pick.id) n.item = it;
            for (const QString& d : n.item.after) {
                for (const queue::Item& it : items)
                    if (it.id == d) n.deps << it;
                n.reports << readText(queue::reportPath(qdir, d));
            }
            n.branch = queue::branchFor(n.item, [&](const QString& b) { return branchExists(root, b); });
            return n;
        },
        [this, root](const Next& n) {
            QueueRunner& run = m_queues[root];
            run.ticking = false;
            if (!run.on) return;
            queueIntegrationLookUp(root, n.lookups);
            run.waitsOnGit = n.gitWaits;
            // Nothing tells Cortland of a merge or a pull.
            if (n.mergeWaits && m_queueClock && !m_queueClock->isActive()) m_queueClock->start();
            const QString whyBefore = run.why;
            bool noWindow = false;
            if (!n.error.isEmpty()) {
                run.why = n.error;
            } else if (n.pick.id.isEmpty()) {
                // Say why each ready item waits; with every slot taken they
                // all wait for the same thing, so say that once.
                QStringList waits;
                for (auto it = n.pick.waiting.cbegin(); it != n.pick.waiting.cend(); ++it)
                    waits << QStringLiteral("%1 %2").arg(it.key(), it.value());
                waits.sort();
                if (run.starting.isEmpty())
                    run.why = waits.isEmpty() || n.pick.full.isEmpty() ? waits.join(QStringLiteral("; ")) : n.pick.full;
            } else if (const QString qdir = queue::queueDir(root);
                       !stillPicked(qdir, n.item) || !depsMoved(qdir, n.item, n.deps).isEmpty() ||
                       std::any_of(n.deps.cbegin(), n.deps.cend(),
                                   [&run](const queue::Item& d) { return run.updating.contains(d.id); })) {
                // Changed since it was picked (a fix marked ready moved in
                // front of it, it was dropped, or something it's after was
                // retried, dropped or is being updated): not started; the
                // tick below picks again.
            } else {
                run.starting.insert(n.item.id);
                const queue::Item item = n.item;
                const queue::Base base = n.pick.base;
                const QString branch = n.branch;
                // The handoff for each dependency, in `after` order.
                QStringList packed;
                for (int i = 0; i < n.deps.size(); ++i) {
                    const queue::Item& d = n.deps.at(i);
                    // id \x1f title \x1f branch \x1f report
                    packed << QStringList{d.id, d.title, d.branch, n.reports.value(i)}.join(QChar(0x1f));
                }
                // Workers open in a window's tab for their queue.
                if (!localWindowClient() && !activeWindowClient(true)) {
                    run.starting.remove(item.id);
                    noWindow = true;
                    run.why = QStringLiteral("No Cortland window is open: queue workers run in a window's \"%1\" "
                                             "tab, so nothing starts until one is")
                                  .arg(queueTabTitle(root, queueTabKey(root, item)));
                } else {
                    queueStart(root, item, base, branch, packed, n.deps);
                }
            }
            // The panel's header says why nothing starts.
            if (run.why != whyBefore) queueChanged(root);
            // With no window, not again until one attaches (queueWindowAttached).
            if (run.tickAgain || (!n.pick.id.isEmpty() && !noWindow)) queueTick(root);
        });
}

// config.toml changed: tick every queue that runs, as the pick reads
// [queue] max_running fresh. A raised limit starts the next ready item now;
// a lowered one stops nothing, it only holds new starts. The tick also
// recomputes the status's why, so it never shows the old limit.
void DaemonServer::queueConfigChanged() {
    gateConfigure();  // [queue] heavy_checks and check_wait apply to cortland-ctl verify too
    if (!m_config || !m_config->queueEnabled()) return;
    QStringList on;
    for (auto it = m_queues.cbegin(); it != m_queues.cend(); ++it)
        if (it->on) on << it.key();
    for (const QString& root : std::as_const(on)) queueTick(root);
}

void DaemonServer::queueTabOpened(const QString& root, const QString& tab, const QString& opened) {
    auto release = [this, root, tab] {
        QueueRunner& r = m_queues[root];
        r.openingTabs.remove(tab);
        const auto waiters = r.tabWaiters.take(tab);
        for (const auto& w : waiters) w();
    };
    auto here = [this, opened] {
        const DaemonSession* s = findSessionByPaneId(opened);
        return s && !s->exited && windowForSession(s);
    };
    if (opened.isEmpty() || here()) {
        QTimer::singleShot(0, this, release);  // after this pane's own start
        return;
    }
    auto* timer = new QTimer(this);
    auto tries = std::make_shared<int>(0);
    connect(timer, &QTimer::timeout, this, [timer, tries, here, release] {
        if (!here() && ++*tries <= 100) return;
        timer->deleteLater();
        timer->stop();
        release();
    });
    timer->start(150);
}

QString DaemonServer::queueTabKey(const QString& root, const queue::Item& item) {
    if (!item.stack.isEmpty()) return item.stack;
    // A loose item's fixes go in its tab: follow fix_of to where it starts
    // (a fix of a stacked item is in that stack, above).
    const QString qdir = queue::queueDir(root);
    queue::Item at = item;
    QSet<QString> seen{at.id};
    while (!at.fixOf.isEmpty() && !seen.contains(at.fixOf)) {
        const auto owner = queue::loadItem(qdir, at.fixOf);
        if (!owner) break;
        if (!owner->stack.isEmpty()) return owner->stack;
        seen.insert(owner->id);
        at = *owner;
    }
    return at.id;
}

QString DaemonServer::queueTabTitle(const QString& root, const QString& tab) {
    const QString qdir = queue::queueDir(root);
    QString name;
    if (queue::isStackId(tab)) {
        if (const auto stack = queue::loadStack(qdir, tab)) name = stack->title;
    } else if (const auto item = queue::loadItem(qdir, tab)) {
        name = item->title;
    }
    // A title may be a Markdown heading ("# Queue: …").
    while (name.startsWith(QLatin1Char('#'))) name.remove(0, 1);
    name = name.simplified();
    if (name.isEmpty()) name = tab.isEmpty() ? QFileInfo(root).fileName() : tab;
    return QStringLiteral("Queue · %1").arg(name).left(80);
}

QString DaemonServer::queueTabPane(const QString& root, const QString& tab) const {
    // The newest of the tab's worker panes still open in a window: they're
    // all in it (the first opened it, the rest split from one there). Only
    // panes of this stack (or loose item): another queue's are in its own tab.
    const QString qdir = queue::queueDir(root);
    QString best;
    QDateTime newest;
    for (const taskboard::Task& t : m_tasks) {
        if (t.leadPane != kLeadPrefix + root || t.queueItem.isEmpty()) continue;
        if (!best.isEmpty() && t.created <= newest) continue;
        QString live;
        for (const taskboard::Worker& w : t.workers) {
            const DaemonSession* s = w.paneId.isEmpty() ? nullptr : findSessionByPaneId(w.paneId);
            if (s && !s->exited && !s->paneless && windowForSession(s)) live = w.paneId;
        }
        if (live.isEmpty()) continue;
        // Read its item only now: most of the queue's tasks are long done.
        const auto item = queue::loadItem(qdir, t.queueItem);
        if (!item || queueTabKey(root, *item) != tab) continue;
        best = live;
        newest = t.created;
    }
    return best;
}

QJsonObject DaemonServer::queueWorkerSpawn(const QString& root, const queue::Item& item, const QString& taskId,
                                           const QStringList& argv, bool brief, const QStringList& identity) const {
    const QString qdir = queue::queueDir(root);
    const QString evidence = queue::evidenceDir(qdir, item.id);
    QJsonObject spawn{{QStringLiteral("action"), QStringLiteral("task_spawn")},
                      {QStringLiteral("task"), taskId},
                      {QStringLiteral("role"), item.id},
                      {QStringLiteral("text"), queue::workerPart(item, evidence)},
                      {QStringLiteral("done_when"), queue::workerDoneWhen(item)},
                      {QStringLiteral("command"), QJsonArray::fromStringList(argv)},
                      {QStringLiteral("brief"), brief},
                      {QStringLiteral("worktree"), item.branch},
                      {QStringLiteral("direction"), QStringLiteral("right")},
                      {QStringLiteral("sandbox"), item.sandbox},
                      // Nobody's there to answer Claude Code's folder trust prompt; the
                      // sandbox can't see a git config outside home (a dotfiles link);
                      // and the task file is in the main checkout.
                      {QStringLiteral("sandbox_trust"), true},
                      {QStringLiteral("sandbox_ro"), QJsonArray{taskboard::tasksDir(root, root)}},
                      {QStringLiteral("sandbox_rw"),
                       QJsonArray::fromStringList(QStringList(item.sandboxAllow) << evidence)}};
    if (!identity.isEmpty()) spawn[QStringLiteral("env")] = QJsonArray::fromStringList(identity);
    // Its worktree in the queue's repository, not in the folder of the
    // (sandboxed) worker it's split beside.
    spawn[QStringLiteral("worktree_repo")] = root;
    return spawn;
}

void DaemonServer::queueStart(const QString& root, const queue::Item& item, const queue::Base& base,
                              const QString& branch, const QStringList& packedDeps, const QList<queue::Item>& deps) {
    // Each allowed path as queue allow checks it, again now (before its
    // branch is made): the item file may name any (never the whole home, nor
    // /). And what widens how it runs must be what you approved
    // (queue::privilegedTrusted): the file may have come with a pull.
    QString refused = sandboxAllowError(item);
    if (refused.isEmpty()) queue::privilegedTrusted(queue::TrustStore(), root, item, &refused);
    if (!refused.isEmpty()) {
        QueueRunner& run = m_queues[root];
        run.starting.remove(item.id);
        run.why = QStringLiteral("%1 couldn't start: %2").arg(item.id, refused);
        const QString qdir = queue::queueDir(root);
        // Back to a draft, so the next tick doesn't pick it again: yours to fix.
        if (auto fresh = queue::loadItem(qdir, item.id); fresh && fresh->state == queue::State::Ready) {
            fresh->state = queue::State::Draft;
            fresh->reason = QStringLiteral("couldn't start: %1").arg(refused);
            queue::saveItem(qdir, *fresh);
        }
        queueChanged(root);
        return;
    }
    struct Prepared {
        QString error;
        QString moved;         // what it was picked on isn't so any more: not started, picked again
        bool made = false;     // its branch was made now, at baseCommit
        QStringList identity;  // GIT_AUTHOR_* / GIT_COMMITTER_* from the host's git config
        QString trustLog;      // an agy worker's worktree trust (trustItemWorktree)
        QString baseCommit;    // the commit the branch started from (Item::baseCommit)
    };
    // Not started after all: what this launch made goes (only its own
    // branch, still where it was made), its slot is free, and the runner
    // picks again from things as they are now.
    auto standDown = [this, root, id = item.id, branch](const Prepared& p, const QString& why) {
        qInfo("queue %s: %s isn't started, picked again: %s", qPrintable(root), qPrintable(id), qPrintable(why));
        inBackground(
            this,
            [root, branch, made = p.made, at = p.baseCommit]() {
                if (!made) return false;
                worktree::remove(branch, root, false);  // an agy worker's, made ahead; most have none yet
                return git(root, {QStringLiteral("update-ref"), QStringLiteral("-d"), QStringLiteral("refs/heads/") + branch, at}).ok;
            },
            [this, root, id](bool) {
                m_queues[root].starting.remove(id);
                queueTick(root);
                queueChanged(root);
            });
    };
    // Couldn't start (no git branch, no worker command, no task, or its pane
    // refused): back to a draft with why, so the tick its save sets off
    // doesn't pick it again (and make another branch and task each time).
    // The draft is saved before its slot is freed, so no tick sees it ready
    // and not starting. What this launch made goes, as standDown's does, and
    // the runner goes on with the next ready item.
    auto couldntStart = [this, root, id = item.id, branch](bool made, const QString& at, const QString& why) {
        qInfo("queue %s: %s couldn't start: %s", qPrintable(root), qPrintable(id), qPrintable(why));
        const QString qdir = queue::queueDir(root);
        m_queues[root].why = QStringLiteral("%1 couldn't start: %2").arg(id, why);
        if (auto fresh = queue::loadItem(qdir, id); fresh && fresh->state == queue::State::Ready) {
            fresh->state = queue::State::Draft;
            fresh->reason = QStringLiteral("couldn't start: %1").arg(why);
            queue::saveItem(qdir, *fresh);
        }
        inBackground(
            this,
            [root, branch, made, at]() {
                if (!made || at.isEmpty()) return false;
                // Its worktree, if one was made for it (an agy worker's ahead,
                // or the spawn's): the branch stays if that can't go.
                const auto trees = worktree::list(root);
                if (!trees.value) return false;
                const bool checkedOut = std::any_of(trees.value->cbegin(), trees.value->cend(),
                                                    [&](const worktree::Info& w) { return w.branch == branch; });
                if (checkedOut && !worktree::remove(branch, root, false).value) return false;
                return git(root, {QStringLiteral("update-ref"), QStringLiteral("-d"), QStringLiteral("refs/heads/") + branch, at}).ok;
            },
            [this, root, id](bool) {
                m_queues[root].starting.remove(id);
                queueTick(root);
                queueChanged(root);
            });
    };
    // The rest, once the branch is made: deferred while another worker is
    // opening the queue's tab, so it splits beside that one rather than
    // opening a second tab.
    auto launch = std::make_shared<std::function<void(const Prepared&)>>();
    std::weak_ptr<std::function<void(const Prepared&)>> self = launch;
    const QString tab = queueTabKey(root, item);
    *launch = [this, root, item, base, branch, packedDeps, deps, tab, standDown, couldntStart, self](const Prepared& prepared) {
            if (QueueRunner& r = m_queues[root]; r.openingTabs.contains(tab)) {
                if (auto again = self.lock()) r.tabWaiters[tab] << [again, prepared] { (*again)(prepared); };
                return;
            }
            if (!prepared.trustLog.isEmpty()) qInfo("cortlandd: %s", qPrintable(prepared.trustLog));
            const QString& gitError = prepared.error;
            QueueRunner& run = m_queues[root];
            const QString qdir = queue::queueDir(root);
            // The files once more: this may have waited for the queue's tab.
            QString moved = prepared.moved;
            if (moved.isEmpty() && !stillPicked(qdir, item)) moved = QStringLiteral("%1 changed while it was starting").arg(item.id);
            if (moved.isEmpty()) moved = depsMoved(qdir, item, deps);
            if (!moved.isEmpty()) return standDown(prepared, moved);
            auto giveUp = [&](const QString& why) { couldntStart(prepared.made, prepared.baseCommit, why); };
            if (!gitError.isEmpty()) return giveUp(gitError);
            // Beside a worker in its queue's tab (its stack's, or its own if
            // it's in none), else in a new one (none is open yet, or you
            // closed it): that worker's pane is its first.
            const QString splitFrom = queueTabPane(root, tab);
            const bool opensTab = splitFrom.isEmpty();
            const QStringList argv = queue::workerArgv(item, m_config->queueWorker());
            if (argv.isEmpty()) return giveUp(QStringLiteral("no worker command (set worker: or [queue] worker)"));

            queue::Item planned = item;
            planned.branch = branch;
            planned.base = base.branch;
            planned.baseCommit = prepared.baseCommit;
            QList<queue::Handoff> handoffs;
            for (const QString& p : packedDeps) {
                const QStringList f = p.split(QChar(0x1f));
                handoffs << queue::Handoff{f.value(0), f.value(1), f.value(2), queue::itemPath(qdir, f.value(0)), f.value(3)};
            }

            // The item's task, led by the queue.
            taskboard::Task t;
            t.request = queue::taskRequest(planned, handoffs);
            t.title = QStringLiteral("Queue %1: %2").arg(item.id, item.title).left(80);
            t.leadPane = kLeadPrefix + root;
            t.queueItem = item.id;  // clients read it, not the title
            t.created = QDateTime::currentDateTimeUtc();
            const QString dir = taskboard::tasksDir(root, root);
            QString error;
            bool made = false;
            for (int attempt = 0; attempt < 5 && !made; ++attempt) {
                t.id = taskboard::newId([&](const QString& id) {
                    return m_tasks.contains(id) || QFileInfo::exists(QDir(dir).filePath(id + QStringLiteral(".md")));
                });
                if (t.id.isEmpty()) break;
                t.file = QDir(dir).filePath(t.id + QStringLiteral(".md"));
                made = taskboard::createNew(t.file, taskboard::render(t), &error);
            }
            if (!made) return giveUp(error.isEmpty() ? QStringLiteral("couldn't create its task") : error);
            // Its evidence folder: the one folder of the main checkout its
            // sandbox may write (its task file only read), so screenshots
            // outlive the worker's scratch folder. A retry keeps what's there.
            const QString evidence = queue::evidenceDir(qdir, item.id);
            if (!QDir().mkpath(evidence) || QFileInfo(evidence).isSymLink())
                return giveUp(QStringLiteral("couldn't make its evidence folder %1").arg(evidence));
            m_tasks.insert(t.id, t);
            pushTaskChange(&m_tasks[t.id]);
            const QString taskId = t.id;

            QJsonObject spawn = queueWorkerSpawn(root, planned, taskId, argv, true, prepared.identity);
            if (opensTab) {
                spawn[QStringLiteral("new_tab_title")] = queueTabTitle(root, tab);
                spawn[QStringLiteral("cwd")] = root;
                run.openingTabs.insert(tab);
            } else {
                spawn[QStringLiteral("split_from")] = splitFrom;
            }
            auto* conn = new IpcConnection(
                [this, root, item, base, branch, deps, taskId, opensTab, tab, couldntStart, made = prepared.made,
                 baseCommit = prepared.baseCommit](const QJsonObject& resp) {
                    QueueRunner& q = m_queues[root];
                    // The tab is open (or failed to): the workers waiting for
                    // it go on, beside this one once its session is here (the
                    // window starts it as the pane appears).
                    if (opensTab) {
                        const QString opened = resp.value(QStringLiteral("result")).toObject()
                                                   .value(QStringLiteral("pane")).toObject()
                                                   .value(QStringLiteral("pane_id")).toString();
                        queueTabOpened(root, tab, opened);
                    }
                    const QString qdir = queue::queueDir(root);
                    taskboard::Task* task = m_tasks.contains(taskId) ? &m_tasks[taskId] : nullptr;
                    if (!resp.value(QStringLiteral("ok")).toBool()) {
                        const QString why = resp.value(QStringLiteral("error")).toString();
                        if (task) {
                            task->done = true;
                            logToTask(*task, QStringLiteral("Cortland"), QString(), QStringLiteral("done"),
                                      QStringLiteral("The worker couldn't start: %1").arg(why));
                        }
                        // Its slot is freed once it's a draft (couldntStart).
                        couldntStart(made, baseCommit, why);
                        return;
                    }
                    q.starting.remove(item.id);
                    const QJsonObject pane = resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject();
                    auto fresh = queue::loadItem(qdir, item.id);
                    queue::Item run = fresh ? *fresh : item;
                    run.task = taskId;
                    run.workerId = pane.value(QStringLiteral("worker")).toString();
                    run.branch = branch;
                    run.base = base.branch;
                    run.baseCommit = baseCommit;
                    run.worktree = worktree::pathForBranch(branch, root);
                    if (!fresh || !queue::apply(run, queue::Event::Start)) {
                        // Dropped (or changed by hand) while it was starting.
                        queueEndRun(root, run, false, false);
                        return;
                    }
                    run.started = now();
                    queue::saveItem(qdir, run);
                    q.why.clear();
                    queueRecordConversation(pane.value(QStringLiteral("pane_id")).toString());
                    queueWatch(root);  // starts the timeout clock
                    // Something it builds on retried or dropped as its pane
                    // opened: stale, as if it had started a moment sooner.
                    for (const queue::Item& d : deps) {
                        const auto cur = queue::loadItem(qdir, d.id);
                        if (cur && cur->state != queue::State::Dropped && cur->task == d.task) continue;
                        queueMarkStale(root, d.id, item.id);
                        queueTick(root);
                        return;
                    }
                    // A worker that stopped (at a prompt, or its turn over) before
                    // the item was running: what it said then counts now.
                    const QString paneId = pane.value(QStringLiteral("pane_id")).toString();
                    if (const DaemonSession* s = findSessionByPaneId(paneId); s && s->agent && !s->exited) {
                        const QString st = s->agent->stateName();
                        if (st == QLatin1String("ready") || st == QLatin1String("done"))
                            queueWorkerEvent(paneId, {{QStringLiteral("type"), QStringLiteral("agent_state")},
                                                      {QStringLiteral("state"), st}});
                    }
                    queueTick(root);
                },
                this);
            handleTask(conn, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        };
    // An agy worker: its worktree made now, in the place its spawn would make
    // it (which then reuses it), and trusted for agy there.
    if (m_queueLaunchHook) m_queueLaunchHook(item.id);
    const bool agy = m_config && agytrust::isAgyCommand(queue::workerArgv(item, m_config->queueWorker()));
    inBackground(
        this,
        [root, item, deps, base, branch, agy, cache = queueIntegrationCache()]() -> Prepared {
            Prepared p;
            p.moved = launchMoved(root, item, base, deps, *cache);
            if (!p.moved.isEmpty()) return p;
            if (!branchExists(root, branch)) {
                // The very commit it was picked on and just found again, not
                // the branch as it is by now.
                const Git g = git(root, {QStringLiteral("branch"), branch, base.commit});
                p.made = g.ok;
                if (!g.ok) p.error = QStringLiteral("git branch failed: %1").arg(g.err.trimmed());
                // Pinned now: the base is free to move on after this.
                const Git c = git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("-q"),
                                         branch + QStringLiteral("^{commit}")});
                if (g.ok && c.ok) p.baseCommit = c.out.trimmed();
            } else {
                // There already (a retry): where it left its base.
                const Git c = git(root, {QStringLiteral("merge-base"), base.branch, branch});
                if (c.ok) p.baseCommit = c.out.trimmed();
            }
            p.identity = gitIdentityEnv(root);
            if (agy && p.error.isEmpty()) {
                const worktree::Result<QString> wt = worktree::ensure(branch, root, worktree::Source::UntrustedBranch);
                // Not made: the spawn's own ensure says why.
                if (wt.value) p.trustLog = trustItemWorktree(root, branch, *wt.value);
            }
            return p;
        },
        [launch](const Prepared& prepared) { (*launch)(prepared); });
}

// --- Ending a run -----------------------------------------------------------------

void DaemonServer::queueClosePane(const QString& paneId) {
    DaemonSession* s = paneId.isEmpty() ? nullptr : findSessionByPaneId(paneId);
    if (!s || s->exited) return;
    DaemonClient* win = windowForSession(s);
    if (!win) {
        destroySession(s->id, true);
        return;
    }
    // close_tab: a pane left alone in its tab (the queue's shell closed)
    // goes with its tab; the window otherwise won't close a tab's last pane.
    forwardToWindow(nullptr,
                    {{QStringLiteral("action"), QStringLiteral("pane_close")},
                     {QStringLiteral("pane_id"), paneId},
                     {QStringLiteral("close_tab"), true}},
                    QString(),
                    [paneId](const QJsonObject& resp) {
                        if (!resp.value(QStringLiteral("ok")).toBool())
                            qWarning("cortlandd: queue: couldn't close pane %s: %s", qPrintable(paneId),
                                     qPrintable(resp.value(QStringLiteral("error")).toString()));
                    },
                    win);
}

void DaemonServer::queueSpawnFailed(const QString& token) {
    if (token.isEmpty()) return;
    m_failedSpawns.insert(token);
    QStringList strays;
    for (const DaemonSession* s : std::as_const(m_sessions))
        if (!s->exited && queueSpawnHasFailed(*s)) strays << s->id;
    for (const QString& sid : std::as_const(strays)) {
        qInfo("cortlandd: queue: stopping session %s: its start failed as its pane opened", qPrintable(sid));
        // Not through a window (queueClosePane), which would answer only once
        // what it runs on is gone.
        destroySession(sid, true);
    }
}

bool DaemonServer::queueSpawnHasFailed(const DaemonSession& s) const {
    const QString token = s.meta.value(QStringLiteral("spawnToken")).toString();
    return !token.isEmpty() && m_failedSpawns.contains(token);
}

void DaemonServer::queueEndRun(const QString& root, const queue::Item& run, bool removeWorktree, bool force) {
    // Its checks, if they wait for a permit, aren't wanted; if they run, what
    // they find is dropped.
    if (QueueRunner& q = m_queues[root]; q.checking.remove(run.id)) {
        q.checkRuns.remove(run.id);
        gateCancelItem(root, run.id);
    }
    m_queues[root].windowWaiting.remove(run.id);
    m_queues[root].reviewWaiting.remove(run.id);
    queueBaselineCancel(root, run.id);
    queueCandidateItemMoved(root, run);
    if (m_tasks.contains(run.task)) {
        taskboard::Task& t = m_tasks[run.task];
        // The worker's pane, and a reviewer's still open.
        for (const taskboard::Worker& w : t.workers)
            if (w.id == run.workerId || w.role == QLatin1String("reviewer") || w.role == QLatin1String("drafter"))
                queueClosePane(w.paneId);
        if (!t.done) {
            t.done = true;
            logToTask(t, QStringLiteral("Cortland"), QString(), QStringLiteral("done"),
                      QStringLiteral("Queue item %1 left the run (%2).").arg(run.id, queue::stateName(run.state)));
        }
    }
    if (!removeWorktree || run.worktree.isEmpty() || run.branch.isEmpty()) return;
    const QString id = run.id, path = run.worktree, branch = run.branch;
    // After the pane has closed, so nothing runs in the folder.
    QTimer::singleShot(1500, this, [this, root, id, path, branch, force] {
        inBackground(
            this,
            [root, path, branch, force]() -> QString {
                // agy's trust in it, if Cortland gave it, goes with the folder.
                auto untrustGone = qScopeGuard([] {
                    QString log;
                    agytrust::forgetGone(&log);
                    if (!log.isEmpty()) qInfo("cortlandd: %s", qPrintable(log));
                });
                if (!QFileInfo(path).isDir()) return QStringLiteral("already gone");
                if (!force && worktree::isDirty(path))
                    return QString::fromLatin1(queue::kUncommittedNote);
                const auto res = worktree::remove(branch, root, force);
                return res.value ? QStringLiteral("removed (branch %1 kept)").arg(branch)
                                 : QStringLiteral("left in place: %1").arg(res.error);
            },
            [root, id](const QString& note) {
                const QString qdir = queue::queueDir(root);
                if (auto it = queue::loadItem(qdir, id)) {
                    it->worktreeNote = note;
                    queue::saveItem(qdir, *it);
                }
            });
    });
}

void DaemonServer::queueMarkStale(const QString& root, const QString& id, const QString& only) {
    const QString qdir = queue::queueDir(root);
    const QList<queue::Item> items = queue::loadItems(qdir);
    for (const QString& sid : queue::staleAfter(items, id)) {
        if (!only.isEmpty() && sid != only) continue;
        auto it = queue::loadItem(qdir, sid);
        if (!it) continue;
        if (!queueApply(root, *it, queue::Event::DependencyChanged, nullptr,
                          QStringLiteral("base changed: %1 was retried or dropped").arg(id)))
            continue;
        queue::saveItem(qdir, *it);
        // Its checks, if they wait for a permit, leave the line now; if they
        // run, what they find is dropped (as queueEndRun does).
        if (QueueRunner& q = m_queues[root]; q.checking.remove(sid)) {
            q.checkRuns.remove(sid);
            gateCancelItem(root, sid);
        }
        m_queues[root].windowWaiting.remove(sid);
        queueBaselineCancel(root, sid);
        // Its worker builds on work that's gone: it stops, and you retry or drop it.
        QString pane;
        if (m_tasks.contains(it->task)) {
            taskboard::Task& t = m_tasks[it->task];
            if (taskboard::Worker* w = t.worker(it->workerId)) {
                pane = w->paneId;
                const QString text = QStringLiteral(
                    "Stop: %1, which this item builds on, was retried or dropped, so your base is gone. Don't "
                    "commit anything more; the person will retry this item on the new base or drop it.")
                                         .arg(id);
                if (const DaemonSession* s = findSessionByPaneId(pane); s && !s->exited) {
                    w->status = QStringLiteral("stale");
                    deliverMail(pane, agentmail::wrap(QStringLiteral("Cortland"), text,
                                                      {{QStringLiteral("task"), t.id},
                                                       {QStringLiteral("kind"), QStringLiteral("stale")}}));
                    logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("stale"), text);
                }
            }
        }
        queueNeedsYou(root, *it, pane);
    }
}

// --- What workers send their lead --------------------------------------------------

bool DaemonServer::queueWorkerEvent(const QString& childId, const QJsonObject& event) {
    const QString root = queueRootOf(m_parentOf.value(childId));
    if (root.isEmpty()) return false;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(childId, &w);
    if (!t || !w || t->done) return true;
    // Its conversation, if its pane wasn't there yet as it started.
    queueRecordConversation(childId);
    // A turn that's over, however it ended: what its sandbox's proxy saw in it
    // says nothing about the next one.
    const auto turnOver = qScopeGuard([this, childId, over = event.value(QStringLiteral("type")).toString() != QLatin1String("agent_state") ||
                                                             event.value(QStringLiteral("state")).toString() == QLatin1String("done")] {
        if (DaemonSession* s = over ? findSessionByPaneId(childId) : nullptr) s->networkTurn.restart();
    });
    // The item's reviewer, not its worker.
    if (w->role == QLatin1String("reviewer")) {
        queueReviewerEvent(root, *t, *w, event);
        return true;
    }
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, w->role);  // the worker's role is its item's id
    if (!item || item->task != t->id) return true;
    const QString type = event.value(QStringLiteral("type")).toString();
    const queue::State was = item->state;
    auto lastLog = [&](const QString& kind) {
        for (auto e = t->log.crbegin(); e != t->log.crend(); ++e)
            if (e->kind == kind) return e->text;
        return QString();
    };

    // Anything but its turn ending without a report: no idle clock.
    if (type == QLatin1String("report") || type == QLatin1String("question") || type == QLatin1String("exit"))
        queueWorkerActive(root, w->id, item->id);
    if (type == QLatin1String("report")) {
        if (item->state == queue::State::Blocked && queue::apply(*item, queue::Event::Answer))
            queue::saveItem(qdir, *item);
        queueEndDraft(qdir, *item);  // no question waits now
        if (item->state != queue::State::Running) return true;
        queueReportCommitted(root, item->id, item->task, lastLog(QStringLiteral("report")),
                             event.value(QStringLiteral("claims")).toObject());
        return true;
    }
    if (type == QLatin1String("question")) {
        // "sandbox denied: …" as the question makes it a denial (blockedKind).
        const QString question = lastLog(QStringLiteral("question"));
        // Asked again before the last one was answered: still blocked, on
        // this one now. It goes where a first one would, unless you already
        // have the last one: then this one is yours too.
        if (const QString kind = queue::blockedKind(*item);
            kind == QLatin1String("question") || kind == QLatin1String("sandbox")) {
            const bool yours = item->leadAsked.isEmpty();
            item->reason = queue::shortReason(question);
            item->leadAsked.clear();
            item->leadDelivered.clear();
            item->leadNote.clear();
            // Nor is there anything to look after in the last one's message.
            if (item->unsent == QLatin1String("question")) queue::clearUnsent(*item);
            queue::saveItem(qdir, *item);
            queueEndDraft(qdir, *item);  // a draft was for the last one
            queueRouteQuestion(root, *item, childId, question, yours);
            return true;
        }
        if (queueApply(root, *item, queue::Event::Ask, nullptr, queue::shortReason(question))) {
            queue::saveItem(qdir, *item);
            queueRouteQuestion(root, *item, childId, question);
        }
        return true;
    }
    if (type == QLatin1String("exit")) {
        const int code = event.value(QStringLiteral("exit_code")).toInt();
        // An agent that gives up on a host its sandbox refused may exit rather
        // than end its turn: the refusal is what to say, not the exit.
        if (code > 0 && (!queue::deniedHost(*item).isEmpty() ||
                         (item->state == queue::State::Running && queueStoppedByHost(root, *item, childId)))) {
            queueTick(root);
            return true;
        }
        if (item->state == queue::State::Blocked) queue::apply(*item, queue::Event::Answer);
        if (queueApply(root, *item, queue::Event::Exit, nullptr,
                         code < 0 ? QStringLiteral("the worker ended") : QStringLiteral("the worker exited (code %1)").arg(code)))
            queue::saveItem(qdir, *item);
        else if (item->state != was)
            queue::saveItem(qdir, *item);
        queueTick(root);
        return true;
    }
    if (type == QLatin1String("agent_state")) {
        const QString state = event.value(QStringLiteral("state")).toString();
        static const QString prompt = QLatin1String(queue::kPromptReason) + QStringLiteral(" in pane %1");
        if (state == QLatin1String("ready") && item->state == queue::State::Running) {
            if (queueApply(root, *item, queue::Event::Ask, nullptr, prompt.arg(shortIdOf(childId)))) {
                queue::saveItem(qdir, *item);
                queueNeedsYou(root, *item, childId);
            }
        } else if (state == QLatin1String("done") && item->state == queue::State::Running) {
            queueTurnEnded(root, *item, childId);
        } else if (state == QLatin1String("working")) {
            queueWorkerActive(root, w->id, item->id);
            // At work again: a prompt it waited on is answered, an API error,
            // login or idle block is over.
            const QString kind = queue::blockedKind(*item);
            if ((kind == QLatin1String("prompt") || kind == QLatin1String("api_error") ||
                 kind == QLatin1String("login") || kind == QLatin1String("idle")) &&
                queue::apply(*item, queue::Event::Answer))
                queue::saveItem(qdir, *item);
        }
        return true;
    }
    return true;
}

void DaemonServer::queueMessaged(const QString& paneId) {
    const QString root = queueRootOf(m_parentOf.value(paneId));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(paneId, &w);
    if (!t || !w || t->done) return;
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, w->role);
    if (item && item->task == t->id && item->state == queue::State::Blocked &&
        queue::apply(*item, queue::Event::Answer)) {
        queue::saveItem(qdir, *item);
        w->status = QStringLiteral("working");
        saveTask(*t);
        queueEndDraft(qdir, *item);  // answered: a draft request for it goes
    }
}

QString DaemonServer::queueRefusedHost(const QString& paneId) const {
    const DaemonSession* s = findSessionByPaneId(paneId);
    if (!s || !s->sandboxHosts()) return {};
    return s->networkTurn.stoppedBy(headlessvt::readVisible(s->replay.snapshot(), s->lastCols, s->lastRows, 20));
}

bool DaemonServer::queueStoppedByHost(const QString& root, queue::Item& item, const QString& paneId) {
    const QString host = queueRefusedHost(paneId);
    if (host.isEmpty() ||
        !queueApply(root, item, queue::Event::Ask, nullptr, QLatin1String(queue::kSandboxReason) + QStringLiteral(": ") + host))
        return false;
    queue::saveItem(queue::queueDir(root), item);
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                  QStringLiteral("%1 stopped after its sandbox refused %2, which allow_hosts in config.toml doesn't list. "
                                 "Add it there and run the item again, or tell the worker how to do without it.")
                      .arg(item.workerId, host));
    queueNeedsYou(root, item, paneId);
    return true;
}

void DaemonServer::queueTurnEnded(const QString& root, queue::Item& item, const QString& paneId) {
    const DaemonSession* s = findSessionByPaneId(paneId);
    if (!s) return;
    // First: the agent shows a refusal as a network or API error, and can't
    // have hit a limit of a model it didn't reach.
    if (queueStoppedByHost(root, item, paneId)) return;
    const QString screen = headlessvt::readVisible(s->replay.snapshot(), s->lastCols, s->lastRows, 20);
    const QString qdir = queue::queueDir(root);
    if (const QString line = queue::rateLimitLine(screen); !line.isEmpty()) {
        // Nothing new starts until you resume: the next worker would hit it too.
        QueueRunner& run = m_queues[root];
        run.on = false;
        run.paused = QStringLiteral("%1's worker hit a usage limit (\"%2\"). Start the runner again once it has reset.")
                         .arg(item.id, line);
        queueSaveRunner(root);
        if (queueApply(root, item, queue::Event::Ask, nullptr, QLatin1String(queue::kLimitReason) + QStringLiteral(": ") + line)) {
            queue::saveItem(qdir, item);
            queueNeedsYou(root, item, paneId);
        }
        queueChanged(root);
        return;
    }
    // Not logged in: yours to fix, in its pane. The runner stays on.
    if (!queue::loginLine(screen).isEmpty()) {
        const bool claude = queue::isClaudeCommand(queue::workerArgv(item, m_config ? m_config->queueWorker() : QString()));
        if (queueApply(root, item, queue::Event::Ask, nullptr, queue::loginBlockedReason(shortIdOf(paneId), claude))) {
            queue::saveItem(qdir, item);
            taskboard::Task* t = m_tasks.contains(item.task) ? &m_tasks[item.task] : nullptr;
            if (t && t->worker(item.workerId))
                logToTask(*t, QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                          QStringLiteral("%1's turn ended not logged in. Log in in its pane, then answer it to go on.")
                              .arg(item.workerId));
            queueNeedsYou(root, item, paneId);
            return;
        }
    }
    if (item.sandbox) {
        if (const QString line = queue::sandboxDenialLine(screen); !line.isEmpty()) {
            if (queueApply(root, item, queue::Event::Ask, nullptr, QLatin1String(queue::kSandboxReason) + QStringLiteral(": ") + line)) {
                queue::saveItem(qdir, item);
                queueNeedsYou(root, item, paneId);
                return;
            }
        }
    }
    // Its turn ended on an API error: yours at once. The runner stays on, as
    // the next worker may well get through.
    if (const QString line = queue::apiErrorLine(screen); !line.isEmpty()) {
        const QString reason = QStringLiteral("%1 %2: %3").arg(QLatin1String(queue::kApiErrorReason), shortIdOf(paneId), line);
        if (queueApply(root, item, queue::Event::Ask, nullptr, reason)) {
            queue::saveItem(qdir, item);
            taskboard::Task* t = m_tasks.contains(item.task) ? &m_tasks[item.task] : nullptr;
            if (t && t->worker(item.workerId))
                logToTask(*t, QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                          QStringLiteral("%1's turn ended on an API error (\"%2\"). Answer it to try again, or open "
                                         "it from its card.")
                              .arg(item.workerId, line));
            queueNeedsYou(root, item, paneId);
            return;
        }
    }
    // Nothing else took it: idle without a report. The clock starts
    // (queueCheckIdle), and background shells still running go on the item.
    QueueRunner& run = m_queues[root];
    run.idle[item.workerId].turnEnded(QDateTime::currentMSecsSinceEpoch());
    if (m_queueClock && !m_queueClock->isActive()) m_queueClock->start();  // queueCheckIdle runs on it
    const int shells = queue::backgroundShells(screen);
    if (shells != run.shells.value(item.id)) {
        if (shells > 0) run.shells.insert(item.id, shells);
        else run.shells.remove(item.id);
        queueChanged(root);
    }
}

void DaemonServer::queueWorkerActive(const QString& root, const QString& workerId, const QString& itemId) {
    if (!m_queues.contains(root)) return;
    QueueRunner& run = m_queues[root];
    if (auto c = run.idle.find(workerId); c != run.idle.end()) c->clear();  // its nudge stays spent
    if (run.shells.remove(itemId)) queueChanged(root);
}

void DaemonServer::queueCheckIdle(const QString& root, queue::Item& item, qint64 nowMs) {
    QueueRunner& run = m_queues[root];
    const auto c = run.idle.find(item.workerId);
    if (c == run.idle.end() || item.state != queue::State::Running) return;
    const qint64 limit = queue::idleTimeoutSeconds(m_config ? m_config->queueIdleTimeout() : QString());
    const queue::IdleClock::Due due = c->due(nowMs, limit);
    if (due == queue::IdleClock::Due::Nothing) return;
    const QString pane = queueWorkerPane(item);
    if (pane.isEmpty()) return;  // gone: queueSweepGoneWorkers has it
    taskboard::Task* t = m_tasks.contains(item.task) ? &m_tasks[item.task] : nullptr;
    taskboard::Worker* w = t ? t->worker(item.workerId) : nullptr;
    if (due == queue::IdleClock::Due::Nudge) {
        const QString text = queue::idleNudgeText((nowMs - c->sinceMs) / 1000);
        c->nudgedAt(nowMs);
        deliverMail(pane, agentmail::wrap(QStringLiteral("Cortland"), text,
                                          {{QStringLiteral("task"), item.task}, {QStringLiteral("kind"), QStringLiteral("idle")}}));
        if (t && w) logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("idle"), text);
        return;
    }
    // Idle again for as long after its nudge: yours, as a prompt block is.
    c->clear();
    run.shells.remove(item.id);
    if (!queueApply(root, item, queue::Event::Ask, nullptr, queue::idleBlockedReason(shortIdOf(pane)))) return;
    queue::saveItem(queue::queueDir(root), item);
    if (t && w)
        logToTask(*t, QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                  QStringLiteral("%1 went idle again without reporting, after its reminder: it's yours. Go to its "
                                 "pane, or message it.")
                      .arg(taskboard::label(*w)));
    queueNeedsYou(root, item, pane);
}

void DaemonServer::queueStopWorker(const QString& root, queue::Item& item, const QString& reason,
                                   const QString& timedOutAfter) {
    const QString qdir = queue::queueDir(root);
    if (item.state == queue::State::Blocked) queue::apply(item, queue::Event::Answer);
    if (!queueApply(root, item, queue::Event::Timeout, nullptr, reason)) return;
    // A timeout is a pause: its conversation, worktree and sandbox stay for Resume.
    item.timedOut = timedOutAfter;
    queue::saveItem(qdir, item);
    QString pane;
    if (m_tasks.contains(item.task)) {
        taskboard::Task& t = m_tasks[item.task];
        if (taskboard::Worker* w = t.worker(item.workerId)) {
            pane = w->paneId;
            w->status = QStringLiteral("stopped");
            logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("stopped"),
                      QStringLiteral("Stopped: %1.").arg(reason));
        }
    }
    // Its process ends; the pane stays, so you can read what it did.
    if (DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane); s && !s->exited && s->pty) {
        s->pty->terminate();
        // Reaped by terminate() itself, its pty sends no exit: it's told here,
        // as its own exit would be, so its worker reads as ended and Resume or
        // Send back can carry it on. Next turn: that may end the session.
        if (s->pty->hasExited()) {
            const QString sid = s->id, task = item.task, workerId = item.workerId;
            QTimer::singleShot(0, this, [this, sid, task, workerId] {
                const DaemonSession* x = m_sessions.value(sid, nullptr);
                if (!x || x->exited) return;
                onSessionExited(sid, -1);
                if (taskboard::Worker* w = m_tasks.contains(task) ? m_tasks[task].worker(workerId) : nullptr)
                    w->status = QStringLiteral("stopped");
            });
        }
    }
    queueNeedsYou(root, item, pane);
    queueTick(root);
}

// --- A worker gone without a word ---------------------------------------------------
//
// A worker's exit comes from its pty. A pane closed in the window (or its
// tab), `task close`, or a cortlandd that stopped ends the session without
// one: destroySession drops the pty and its exit signal together. Without
// this, the item stayed `running` for good, and Retry (review, blocked or
// stale only) couldn't free it.

void DaemonServer::queueWorkerSessionGone(const QString& paneId) {
    const QString root = queueRootOf(m_parentOf.value(paneId));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(paneId, &w);
    // A finished task's panes close on purpose (accept, retry, drop).
    if (!t || !w || t->done || w->role == QLatin1String("reviewer")) return;
    const auto item = queue::loadItem(queue::queueDir(root), w->role);
    if (!item || item->task != t->id || item->workerId != w->id) return;
    queueWorkerGone(root, item->id, QStringLiteral("the worker's pane closed before it reported"));
}

void DaemonServer::queueSweepGoneWorkers(const QString& root) {
    QueueRunner& run = m_queues[root];
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (const queue::Item& it : queue::loadItems(queue::queueDir(root))) {
        // Only running: a blocked item waits on you, and Retry and Drop already work there.
        if (it.state != queue::State::Running) {
            run.workerSeen.remove(it.id);
            run.resumeWaiting.remove(it.id);
            continue;
        }
        if (run.starting.contains(it.id) || run.workerGoing.contains(it.id) || run.resuming.contains(it.id)) continue;
        // Gone already, its resume waiting on a window: once one's open.
        if (const auto w = run.resumeWaiting.constFind(it.id); w != run.resumeWaiting.cend()) {
            if (queueHasWindow()) queueWorkerGone(root, it.id, *w);
            continue;
        }
        if (!queueWorkerPane(it).isEmpty()) {
            run.workerSeen.insert(it.id);
            continue;
        }
        const QDateTime started = QDateTime::fromString(it.started, Qt::ISODate);
        const qint64 startedMs = started.isValid() ? started.toMSecsSinceEpoch() : 0;
        // `started` is to the second: one in this cortlandd's first second isn't from before it.
        if (startedMs + 1000 <= m_queueSinceMs)
            queueWorkerGone(root, it.id, QStringLiteral("the worker's session is gone: Cortland restarted before it reported"));
        else if (run.workerSeen.contains(it.id))
            queueWorkerGone(root, it.id, QStringLiteral("the worker's pane closed before it reported"));
        else if (nowMs - startedMs > 60000)  // the window opens its pane a moment after the spawn
            queueWorkerGone(root, it.id, QStringLiteral("the worker's pane never opened"));
    }
}

void DaemonServer::queueWorkerGone(const QString& root, const QString& id, const QString& why) {
    QueueRunner& run = m_queues[root];
    if (run.workerGoing.contains(id) || run.resuming.contains(id)) return;
    const QString qdir = queue::queueDir(root);
    const auto item = queue::loadItem(qdir, id);
    if (!item || item->state != queue::State::Running) return;
    run.workerGoing.insert(id);
    // Its worktree stays as it is; whether it holds uncommitted work goes in the reason.
    const QString path = item->worktree;
    inBackground(
        this, [path] { return !path.isEmpty() && QFileInfo(path).isDir() && worktree::isDirty(path); },
        [this, root, id, why](bool dirty) {
            QueueRunner& q = m_queues[root];
            q.workerGoing.remove(id);
            q.workerSeen.remove(id);
            const QString qdir = queue::queueDir(root);
            auto it = queue::loadItem(qdir, id);
            if (!it || it->state != queue::State::Running) return;
            if (!queueWorkerPane(*it).isEmpty()) return;  // back meanwhile (a takeover's session)
            // Resumed by itself in its conversation, as Resume does, up to
            // [queue] auto_resume times a run.
            const int cap = m_config ? m_config->queueAutoResume() : 0;
            if (cap > 0 && it->autoResumes < cap && queueResumeError(root, *it, true).isEmpty()) {
                if (!queueHasWindow()) {
                    // Nothing can show its pane: it waits, running, for a
                    // window (queueWindowAttached, the sweep).
                    if (!q.resumeWaiting.contains(id) && m_tasks.contains(it->task))
                        logToTask(m_tasks[it->task], QStringLiteral("Cortland"), QString(), QStringLiteral("note"),
                                  QStringLiteral("%1's worker is gone (%2): it resumes once a Cortland window is open.")
                                      .arg(id, why));
                    q.resumeWaiting.insert(id, why);
                    queueChanged(root);
                    return;
                }
                q.resumeWaiting.remove(id);
                queueResumeItem(
                    root, id, QStringLiteral("Cortland"), {},
                    [this, root, id, why](const QString& e) {
                        if (e.isEmpty()) return;
                        // It couldn't: to review, as without a resume.
                        const auto x = queue::loadItem(queue::queueDir(root), id);
                        if (!x) return;
                        queueWorkerToReview(root, id,
                                            QStringLiteral("%1; resuming it failed: %2")
                                                .arg(queue::goneReason(why, x->autoResumes), e));
                    },
                    why);
                return;
            }
            q.resumeWaiting.remove(id);
            const QString reason = queue::goneReason(
                dirty ? why + QStringLiteral("; its uncommitted changes are left in the worktree") : why, it->autoResumes);
            queueWorkerToReview(root, id, reason);
        });
}

void DaemonServer::queueWorkerToReview(const QString& root, const QString& id, const QString& reason) {
    const QString qdir = queue::queueDir(root);
    auto it = queue::loadItem(qdir, id);
    if (!it || it->state != queue::State::Running || !queueWorkerPane(*it).isEmpty()) return;
    if (!queueApply(root, *it, queue::Event::Exit, nullptr, reason)) return;
    queue::saveItem(qdir, *it);
    if (m_tasks.contains(it->task)) {
        taskboard::Task& t = m_tasks[it->task];
        if (taskboard::Worker* w = t.worker(it->workerId)) {
            if (!w->status.startsWith(QLatin1String("accepted")) && !w->status.startsWith(QLatin1String("exited")) &&
                w->status != QLatin1String("ended"))
                w->status = QStringLiteral("closed");
            logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("exit"),
                      QStringLiteral("Gone: %1. %2 is in review.").arg(reason, id));
        }
    }
    queueChanged(root);
    queueTick(root);
}

bool DaemonServer::queueHasWindow() const { return localWindowClient() || activeWindowClient(true); }

void DaemonServer::queueWindowAttached() {
    // What each pane leads is followed again, now there's a header to show it.
    for (const QueueRunner& q : std::as_const(m_queues))
        if (!q.led.isEmpty()) queueStartLeadWatch();
    if (!m_config || !m_config->queueEnabled() || m_queues.isEmpty()) return;
    if (m_queueClock && !m_queueClock->isActive()) m_queueClock->start();
    queueCheckLimits();
    queueRunHeldChecks(20);
    queueRunHeldReviews(20);
    const QStringList roots = m_queues.keys();
    for (const QString& root : roots) queueTick(root);  // the runners that are on
    queuePrWatchAll();
}

void DaemonServer::queueCheckLimits() {
    checkWaitsLook();
    const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
    bool anyRunning = false;
    QStringList mergeTicks;  // queues to tick for items waiting on a merge
    for (auto r = m_queues.begin(); r != m_queues.end(); ++r) {
        const QString root = r.key();
        queueSweepGoneWorkers(root);
        queueSweepGoneReviewers(root);
        for (queue::Item& it : queue::loadItems(queue::queueDir(root))) {
            if (r->on && (queue::waitsForMerge(it) || (r->waitsOnGit && it.state == queue::State::Ready))) {
                anyRunning = true;
                if (nowUtc.toMSecsSinceEpoch() - r->mergeTickMs >= kMergeTickEveryMs) {
                    r->mergeTickMs = nowUtc.toMSecsSinceEpoch();
                    mergeTicks << root;
                }
            }
            if (queue::reviewerStarted(it)) anyRunning = true;  // its reviewer may go (queueSweepGoneReviewers)
            if (it.state == queue::State::Review && queue::leadHas(it)) {
                anyRunning = true;
                queueCheckLead(root, it, nowUtc);
                continue;
            }
            if (it.state != queue::State::Running && it.state != queue::State::Blocked) continue;
            anyRunning = true;
            const QString defaultTimeout = m_config ? m_config->queueTimeout() : QString();
            // Less a wait in line for checks that's still going (saved once it ends).
            queue::Item ran = it;
            checkWaitsSkip(root, ran, nowUtc.toMSecsSinceEpoch());
            if (const QString why = queue::timeoutReason(ran, nowUtc, defaultTimeout); !why.isEmpty())
                queueStopWorker(root, it, why, queue::timeoutLimit(it, defaultTimeout));
            if (it.state == queue::State::Running) queueCheckIdle(root, it, nowUtc.toMSecsSinceEpoch());
            if (queue::leadHas(it)) queueCheckLead(root, it, nowUtc);
        }
    }
    if (!anyRunning && m_queueClock) m_queueClock->stop();
    for (const QString& root : std::as_const(mergeTicks)) queueTick(root);
}

void DaemonServer::queueWorkerCost(const QString& paneId, double costUsd) {
    const QString root = queueRootOf(m_parentOf.value(paneId));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(paneId, &w);
    if (!t || !w || t->done) return;
    auto item = queue::loadItem(queue::queueDir(root), w->role);
    if (!item || item->task != t->id) return;
    if (const QString why = queue::overBudgetReason(*item, costUsd); !why.isEmpty()) queueStopWorker(root, *item, why);
}

// --- Checks -------------------------------------------------------------------------

// A worker reported: first, is its work committed? The checks run in its
// worktree, uncommitted files included, so a file it forgot to add would pass
// them and be missing from the branch. Anything left (files git ignores
// don't count) goes back to the worker, still running, up to
// kMaxCommitRounds times a run; after that the checks run anyway and the
// leftover is recorded on the item (uncommitted) for the review and you.
void DaemonServer::queueReportCommitted(const QString& root, const QString& id, const QString& task,
                                        const QString& report, const QJsonObject& claims) {
    QueueRunner& run = m_queues[root];
    if (run.committing.contains(id)) return;  // a report's being looked at already
    const auto item = queue::loadItem(queue::queueDir(root), id);
    if (!item) return;
    run.committing.insert(id);
    inBackground(
        this, [worktree = item->worktree] { return worktreeStatus(worktree); },
        [this, root, id, task, report, claims](const WorktreeStatus& st) {
            QueueRunner& q = m_queues[root];
            q.committing.remove(id);
            const QString qdir = queue::queueDir(root);
            auto it = queue::loadItem(qdir, id);
            // Retried, stopped or timed out meanwhile: this report is over.
            if (!it || it->task != task || it->state != queue::State::Running) return;
            const QStringList files = st.paths();
            if (st.ok && !files.isEmpty() && it->commitRounds < queue::kMaxCommitRounds && m_tasks.contains(task)) {
                taskboard::Task& t = m_tasks[task];
                if (taskboard::Worker* w = t.worker(it->workerId)) {
                    ++it->commitRounds;
                    queue::saveItem(qdir, *it);
                    const QString text = queue::uncommittedMessage(files);
                    w->status = QStringLiteral("working");
                    deliverMail(w->paneId, agentmail::wrap(QStringLiteral("Cortland"), text,
                                                           {{QStringLiteral("task"), t.id},
                                                            {QStringLiteral("kind"), QStringLiteral("uncommitted")}}));
                    logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("uncommitted"), text);
                    queueChanged(root);
                    return;
                }
            }
            // Couldn't look (its worktree gone, or not a git checkout): the
            // checks run as before, and the review and you see why.
            it->uncommitted = st.ok ? files : QStringList();
            it->commitNote = !st.ok ? QStringLiteral("couldn't check for uncommitted changes: %1").arg(st.error)
                             : st.unsure.isEmpty()
                                 ? QString()
                                 : QStringLiteral("can't tell whether these have uncommitted changes, as git's filters are off where a "
                                                  "sandboxed agent works: %1")
                                       .arg(gitguard::fileList(st.unsure));
            if (!queueApply(root, *it, queue::Event::Report)) return;
            it->reported = now();
            it->reportClaims =
                claims.isEmpty() ? QString() : QString::fromUtf8(QJsonDocument(claims).toJson(QJsonDocument::Compact));
            ++q.reports[id];  // a review's snapshot from before this is stale
            writeText(queue::reportPath(qdir, id), report + QLatin1Char('\n'));
            queue::saveItem(qdir, *it);
            queueRunChecks(root, id);
        });
}

void DaemonServer::queueSettleChecks(const QString& root, const QString& id, quint64 generation, const QString& reported,
                                     const QJsonObject& resp, qint64 waitedMs, const queue::BaseComparison* base) {
    // Stopped by the upgrade, which says nothing about the work: the item
    // stays checking, and the new cortlandd runs them again (queueRecoverReviews).
    if (m_handedOver) return;
    QueueRunner& q = m_queues[root];
    // Older checks than the item's now (a retry, a new report): their
    // result isn't this report's.
    if (q.checkRuns.value(id).generation != generation) return;
    const QString trigger = q.checkRuns.value(id).trigger;
    q.checking.remove(id);
    q.checkRuns.remove(id);
    const QString qdir = queue::queueDir(root);
    auto it = queue::loadItem(qdir, id);
    if (!it || it->state != queue::State::Checking || it->reported != reported) return;
    it->checked = now();
    it->checksWaitMs = waitedMs;
    QString tail;
    QString repairDetail;  // what goes back to the worker, when that's not all of checksDetail
    QString outcome;       // how this attempt is kept (queue::checkAttempt)
    QJsonObject comparison;  // how its failures compared with the pinned base
    if (!resp.value(QStringLiteral("ok")).toBool()) {
        const QString error = resp.value(QStringLiteral("error")).toString();
        if (error.startsWith(QLatin1String("No checks"))) {
            // A repo with no checks: review shows the report alone.
            queue::apply(*it, queue::Event::ChecksPass);
            it->checks = QStringLiteral("none");
            it->checksDetail.clear();
            outcome = QStringLiteral("none");
        } else {
            // They couldn't run: that's for you to see, not the worker.
            it->autoRounds = queue::kMaxAutoRounds;
            queue::apply(*it, queue::Event::ChecksFail, nullptr, QStringLiteral("checks couldn't run: %1").arg(error));
            it->checksDetail = error;
            outcome = QStringLiteral("couldnt_run");
        }
    } else {
        const QJsonObject res = resp.value(QStringLiteral("result")).toObject();
        const QJsonObject evidence = res.value(QStringLiteral("evidence")).toObject();
        const queue::ChecksOutcome o = queue::checksOutcome(res.value(QStringLiteral("checks")).toArray());
        const QStringList& failed = o.failed;  // the worker's to fix
        const QStringList& waited = o.waited;  // gave up waiting for a lock: the checkout was busy
        const QStringList& flaky = o.intermittent;  // failed, then passed alone: evidence, not a pass
        tail = o.tail;
        const bool pass = res.value(QStringLiteral("failed")).toInt() == 0 && failed.isEmpty() && waited.isEmpty() &&
                          flaky.isEmpty() && res.value(QStringLiteral("status")).toString() != QLatin1String("failed");
        if (evidence.value(QStringLiteral("inputs_changed")).toBool()) {
            // The worktree changed while they ran: the result is about
            // neither version, so it's not published as a pass or a
            // failure, and nothing goes to the worker. Yours, to run again.
            it->autoRounds = queue::kMaxAutoRounds;
            it->checksDetail = QStringLiteral("the worktree changed while the checks ran (commit %1 to %2); their "
                                              "result is stale and wasn't used")
                                   .arg(evidence.value(QStringLiteral("revision")).toString().left(12),
                                        evidence.value(QStringLiteral("revision_after")).toString().left(12));
            tail.clear();
            queue::apply(*it, queue::Event::ChecksFail, nullptr,
                         QStringLiteral("checks' result is stale: %1").arg(it->checksDetail));
            outcome = QStringLiteral("stale");
        } else if (pass) {
            queue::apply(*it, queue::Event::ChecksPass);
            it->checksDetail.clear();
            outcome = QStringLiteral("pass");
        } else if (o.nothingToFix()) {
            // Only a wait for a lock gave up, or a test failed in the run
            // and passed alone: nothing for the worker to change, so it's
            // yours, as checks that couldn't run are. A replay that passed
            // never makes the checks pass.
            it->autoRounds = queue::kMaxAutoRounds;
            it->checksDetail = (flaky + waited).join(QStringLiteral("; "));
            queue::apply(*it, queue::Event::ChecksFail, nullptr,
                         flaky.isEmpty() ? QStringLiteral("checks couldn't finish: %1").arg(it->checksDetail)
                                         : QStringLiteral("checks failed, suspected intermittent: %1").arg(it->checksDetail));
            outcome = flaky.isEmpty() ? QStringLiteral("waited") : QStringLiteral("intermittent");
        } else {
            // Failures the worker could fix, compared with the pinned base
            // (queueCompareWithBase). Only new ones (regressions: they pass
            // there) go back to it, in the bounded automatic round; the rest
            // (failing on the base too, intermittent, couldn't finish,
            // unknown) are the review's and yours. Nothing compared (no
            // failure the base could explain): nothing is known to be new.
            const QJsonArray checks = res.value(QStringLiteral("checks")).toArray();
            const queue::BaseComparison cmp =
                base ? *base
                     : queue::compareWithBase(checks, {}, it->baseCommit,
                                              QStringLiteral("none of its failures is one the base could explain"));
            comparison = cmp.toJson();
            QStringList detail;
            for (const queue::FailureVerdict& f : cmp.failures)
                detail << QStringLiteral("%1: %2 (%3)").arg(f.label(), f.kind, f.why);
            it->checksDetail = (detail.isEmpty() ? failed + flaky + waited : detail).join(QStringLiteral("; "));
            if (cmp.hasRegression()) {
                repairDetail = queue::regressionDetail(cmp);
                tail = queue::regressionTail(checks, cmp);
                queue::apply(*it, queue::Event::ChecksFail);
                outcome = QStringLiteral("fail");
            } else {
                it->autoRounds = queue::kMaxAutoRounds;
                tail.clear();
                queue::apply(*it, queue::Event::ChecksFail, nullptr,
                             QStringLiteral("checks failed, nothing shown new against the base %1: %2")
                                 .arg(it->baseCommit.isEmpty() ? QStringLiteral("(none pinned)") : it->baseCommit.left(12),
                                      cmp.summary()));
                outcome = cmp.labels(QStringLiteral("unknown")).isEmpty() ? QStringLiteral("not_new")
                                                                          : QStringLiteral("unknown");
            }
        }
    }
    // Every attempt kept, whatever came of it (queue::appendAttempt).
    QJsonObject attempt = queue::checkAttempt(*it, resp, waitedMs, outcome);
    if (!comparison.isEmpty()) attempt[QStringLiteral("baseline")] = comparison;
    // Why they ran: a report, or you (Recheck, Update and recheck).
    attempt[QStringLiteral("trigger")] = trigger.isEmpty() ? QStringLiteral("report") : trigger;
    if (QString why; !queue::appendAttempt(qdir, id, attempt, &why) &&
                     m_tasks.contains(it->task))
        logToTask(m_tasks[it->task], QStringLiteral("Cortland"), QString(), QStringLiteral("note"),
                  QStringLiteral("%1's checks couldn't be kept: %2").arg(id, why));
    // Each check's result, for the panel's Check output.
    writeText(queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".checks.json"),
              QString::fromUtf8(QJsonDocument(resp.value(QStringLiteral("result"))
                                                  .toObject()
                                                  .value(QStringLiteral("checks"))
                                                  .toArray())
                                    .toJson(QJsonDocument::Compact)));
    // Passed (or nothing to check): the agent review. Reviewing from
    // now, saved with the review state, so it's never yours (Needs you,
    // Accept) while its reviewer starts.
    const bool review = it->state == queue::State::Review &&
                        (it->checks == QLatin1String("pass") || it->checks == QLatin1String("none"));
    if (review && queueCanReview(*it)) it->reviewPending = now(true);
    queue::saveItem(qdir, *it);
    if (review) queueStartReview(root, id);
    queueScanWeakened(root, id);  // no agent reviews it: for you to see
    // The automatic round: the failure goes back to the same worker.
    if (it->state == queue::State::Running && m_tasks.contains(it->task)) {
        taskboard::Task& t = m_tasks[it->task];
        if (taskboard::Worker* w = t.worker(it->workerId)) {
            const QString text =
                queue::failureMessage(repairDetail.isEmpty() ? it->checksDetail : repairDetail, tail);
            w->status = QStringLiteral("working");
            deliverMail(w->paneId, agentmail::wrap(QStringLiteral("Cortland"), text,
                                                   {{QStringLiteral("task"), t.id},
                                                    {QStringLiteral("kind"), QStringLiteral("checks")}}));
            logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("checks"), text);
        }
    }
    queueTick(root);
}

void DaemonServer::queueRunChecks(const QString& root, const QString& id) {
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, id);
    if (!item) return;
    // Its task unknown (left checking by an earlier cortlandd, and gone): no
    // pane, so the checks can't run, and it's yours.
    const taskboard::Worker* w = m_tasks.contains(item->task) ? m_tasks[item->task].worker(item->workerId) : nullptr;
    const QString pane = w ? w->paneId : QString();
    QueueRunner& run = m_queues[root];
    // Checks for this report already asked for (waiting or running): not
    // launched twice. A newer report replaces them: what they find is dropped.
    if (const auto have = run.checkRuns.constFind(id);
        have != run.checkRuns.cend() && run.checking.contains(id) && have->reported == item->reported)
        return;
    if (run.checking.contains(id)) {
        gateCancelItem(root, id);
        queueBaselineCancel(root, id);
    }
    run.windowWaiting.remove(id);
    const quint64 generation = ++run.checkGeneration;
    const QString trigger = run.checkTrigger.take(id);
    run.checkRuns.insert(id, {generation, item->reported, trigger});
    run.checking.insert(id);
    auto done = [this, root, id, generation, reported = item->reported](const QJsonObject& resp, qint64 waitedMs) {
        // Older checks than the item's now (a retry, a new report): their
        // result isn't this report's.
        if (m_queues[root].checkRuns.value(id).generation != generation) return;
        if (resp.value(QStringLiteral("not_started")).toBool()) return queueHoldChecks(root, id);
        // Failures the worker could fix are compared with the pinned base
        // first; the item stays checking meanwhile.
        if (queueCompareWithBase(root, id, generation, reported, resp, waitedMs)) return;
        queueSettleChecks(root, id, generation, reported, resp, waitedMs, nullptr);
    };
    // They run once the repository's heavy-check permit is free: a run of
    // their own, after any already going in this worktree, so they see the
    // reported work (gatedChecks).
    GateCall call;
    call.pane = pane;
    call.item = id;
    call.queueRoot = root;
    call.done = done;
    // Still wanted when its turn comes: the item still checking this report
    // (not dropped, retried or stale meanwhile).
    call.alive = [this, root, id, generation, reported = item->reported] {
        if (m_queues[root].checkRuns.value(id).generation != generation) return false;
        const auto it = queue::loadItem(queue::queueDir(root), id);
        const bool wanted = it && it->state == queue::State::Checking && it->reported == reported;
        if (!wanted) {
            m_queues[root].checking.remove(id);
            m_queues[root].checkRuns.remove(id);
        }
        return wanted;
    };
    auto note = [this, root, id, generation](const QString& text) {
        if (text.isEmpty() || m_queues[root].checkRuns.value(id).generation != generation) return;
        const auto it = queue::loadItem(queue::queueDir(root), id);
        if (!it || !m_tasks.contains(it->task)) return;
        logToTask(m_tasks[it->task], QStringLiteral("Cortland"), QString(), QStringLiteral("note"),
                  QStringLiteral("%1's checks%2").arg(id, text));
    };
    auto full = [this, call, id, note](const QString& why) {
        if (!why.isEmpty()) note(QStringLiteral(" run in full: ") + why);
        gatedChecks(call, id, false, [note](bool granted, const QString& reason) {
            if (!granted && !reason.isEmpty()) note(QStringLiteral(" wait their turn: ") + reason);
        });
    };
    // Asked for by you (Recheck, Update and recheck): always every check.
    if (!trigger.isEmpty()) return full({});
    narrowOr(call, item->baseCommit, item->worktree, [note](const QString& what) { note(QStringLiteral(": ") + what); }, full);
}

void DaemonServer::queueHoldChecks(const QString& root, const QString& id) {
    QueueRunner& q = m_queues[root];
    const QString trigger = q.checkRuns.take(id).trigger;
    q.checking.remove(id);
    const auto it = queue::loadItem(queue::queueDir(root), id);
    if (!it || it->state != queue::State::Checking) return;
    q.windowWaiting.insert(id, trigger);
    queue::noteTimelineEvent(queue::queueDir(root), id, {{QStringLiteral("event"), QStringLiteral("checks_held")}});
    qInfo("queue %s: %s's checks wait for a window to run in", qPrintable(root), qPrintable(id));
    if (m_tasks.contains(it->task))
        logToTask(m_tasks[it->task], QStringLiteral("Cortland"), QString(), QStringLiteral("note"),
                  QStringLiteral("%1's checks wait: no Cortland window is open to run them. They start once one is.").arg(id));
    queueChanged(root);
    queueTick(root);  // its slot is free
}

void DaemonServer::queueRunHeldChecks(int tries) {
    if (!queueHasWindow()) return;  // the next one to attach comes here
    bool again = false;
    const QStringList roots = m_queues.keys();
    for (const QString& root : roots) {
        QList<queue::Item> held;
        const QStringList ids = m_queues[root].windowWaiting.keys();
        for (const QString& id : ids) {
            const auto it = queue::loadItem(queue::queueDir(root), id);
            if (it && it->state == queue::State::Checking) held << *it;
            else m_queues[root].windowWaiting.remove(id);
        }
        std::stable_sort(held.begin(), held.end(),
                         [](const queue::Item& a, const queue::Item& b) { return a.reported < b.reported; });
        for (const queue::Item& it : std::as_const(held)) {
            // A window just opened is still putting its panes back, and
            // refuses checks for one it doesn't have yet.
            const taskboard::Worker* w = m_tasks.contains(it.task) ? m_tasks[it.task].worker(it.workerId) : nullptr;
            const DaemonSession* s = w ? findSessionByPaneId(w->paneId) : nullptr;
            if (s && !s->exited && !ownsChecks(s) && !windowForSession(s, false) && tries > 0) {
                again = true;
                continue;
            }
            QueueRunner& q = m_queues[root];
            if (const QString trigger = q.windowWaiting.take(it.id); !trigger.isEmpty()) q.checkTrigger.insert(it.id, trigger);
            queueRunChecks(root, it.id);
            queueChanged(root);
        }
    }
    if (again) QTimer::singleShot(500, this, [this, tries] { queueRunHeldChecks(tries - 1); });
}

// --- Accept and send back ---------------------------------------------------------

QString DaemonServer::queueAcceptItem(const QString& root, queue::Item& it, const QString& by, const QString& text,
                                      const QString& commit) {
    const QString qdir = queue::queueDir(root);
    QString error;
    const QueueStackSnap readyBefore = it.stack.isEmpty() ? QueueStackSnap{} : queueStackSnap(root, it.stack);
    const QList<queue::Item> looseBefore = it.stack.isEmpty() ? queue::loadItems(qdir) : QList<queue::Item>();
    if (!queue::apply(it, queue::Event::Accept, &error)) return error;
    it.finished = now();
    it.acceptedBy = by == QLatin1String("you") || by == QLatin1String("lead") ? by : QStringLiteral("agent");
    it.acceptedCommit = commit;
    if (!queue::saveItem(qdir, it, &error)) return error;
    if (m_tasks.contains(it.task)) {
        taskboard::Task& t = m_tasks[it.task];
        if (taskboard::Worker* w = t.worker(it.workerId)) {
            w->status = QStringLiteral("accepted");
            logToTask(t, by, taskboard::label(*w), QStringLiteral("accepted"),
                      text.trimmed().isEmpty() ? QStringLiteral("Accepted.") : text.trimmed());
        }
    }
    queueEndRun(root, it, true, false);
    if (!it.stack.isEmpty()) queueStackReadyCheck(root, it.stack, readyBefore);
    else queueLooseReadyCheck(root, it.id, looseBefore);
    queueTick(root);
    return {};
}

DaemonServer::QueueStackSnap DaemonServer::queueStackSnap(const QString& root, const QString& stack) {
    const QString qdir = queue::queueDir(root);
    QueueStackSnap s;
    s.stack = queue::loadStack(qdir, stack);
    if (s.stack) s.items = queue::loadItems(qdir);
    return s;
}

void DaemonServer::queueStackReadyCheck(const QString& root, const QString& stack, const QueueStackSnap& before) {
    // After, read now: what this accept or drop left, whatever comes next.
    const QueueStackSnap after = queueStackSnap(root, stack);
    if (!after.stack) return;
    inBackground(this, [root] { return defaultBranch(root); }, [this, root, stack, before, after](const QString& def) {
        QString branchBefore;
        if (before.stack)
            if (const queue::StackReady was = queue::stackReady(*before.stack, before.items, def); was.ready)
                branchBefore = was.branch;
        const queue::Stack& st = *after.stack;
        const queue::StackReady rd = queue::stackReady(st, after.items, def);
        if (!rd.ready || rd.dismissed || rd.branch == branchBefore) return;
        // Ready only once every fix is accepted or dropped (a draft holds it):
        // no event while one is open, and one when the last is settled.
        QString reason = rd.fixes.isEmpty()
                             ? QStringLiteral("Every phase is accepted: %1 onto %2 for one PR.").arg(rd.branch, rd.base)
                             : QStringLiteral("Every phase and fix is accepted: %1 onto %2 for one PR.").arg(rd.branch, rd.base);
        queueChanged(root, {},
                     {{QStringLiteral("kind"), QStringLiteral("stack_ready")},
                      {QStringLiteral("id"), stack},
                      {QStringLiteral("stack"), stack},
                      {QStringLiteral("title"), st.title.isEmpty() ? stack : st.title},
                      {QStringLiteral("state"), QStringLiteral("done")},
                      {QStringLiteral("branch"), rd.branch},
                      {QStringLiteral("base"), rd.base},
                      {QStringLiteral("open_fixes"), int(rd.openFixes.size())},
                      {QStringLiteral("reason"), reason},
                      {QStringLiteral("repo"), QFileInfo(root).fileName()}});
    });
}

void DaemonServer::queueLooseReadyCheck(const QString& root, const QString& item, const QList<queue::Item>& before) {
    const QList<queue::Item> after = queue::loadItems(queue::queueDir(root));
    inBackground(this, [root] { return defaultBranch(root); }, [this, root, item, before, after](const QString& def) {
        auto rootOf = [&item](const QList<queue::Item>& items) -> const queue::Item* {
            for (const queue::Item& it : items)
                if (it.id == item) {
                    const QString r = queue::looseRootOf(it, items);
                    for (const queue::Item& x : items)
                        if (!r.isEmpty() && x.id == r) return &x;
                }
            return nullptr;
        };
        const queue::Item* now = rootOf(after);
        if (!now) return;
        const queue::StackReady rd = queue::looseReady(*now, after, def);
        if (!rd.ready || rd.dismissed || rd.prCurrent) return;
        // The same card at the same commit as before: nothing new to tell.
        for (const queue::Item& it : before)
            if (it.id == now->id)
                if (const queue::StackReady was = queue::looseReady(it, before, def);
                    was.ready && was.branch == rd.branch && was.commit == rd.commit)
                    return;
        QString reason;
        if (!rd.prUrl.isEmpty()) {
            const int n = queue::prNumber(rd.prUrl);
            const QString pr = n ? QStringLiteral("PR #%1").arg(n) : QStringLiteral("its PR");
            reason = QStringLiteral("%1 accepted since %2 was published: Update PR moves it to %3.")
                         .arg(rd.commitOf, pr, rd.commit.left(7));
        } else {
            reason = QStringLiteral("Accepted: %1 onto %2 for a PR.").arg(rd.branch, rd.base);
        }
        queueChanged(root, {},
                     {{QStringLiteral("kind"), QStringLiteral("loose_ready")},
                      {QStringLiteral("id"), now->id},
                      {QStringLiteral("title"), now->title},
                      {QStringLiteral("state"), QStringLiteral("done")},
                      {QStringLiteral("branch"), rd.branch},
                      {QStringLiteral("commit"), rd.commit},
                      {QStringLiteral("base"), rd.base},
                      {QStringLiteral("pr_url"), rd.prUrl},
                      {QStringLiteral("open_fixes"), int(rd.openFixes.size())},
                      {QStringLiteral("reason"), reason},
                      {QStringLiteral("repo"), QFileInfo(root).fileName()}});
    });
}

QString DaemonServer::queueKeepFeedback(const QString& root, const QString& id, const QString& text, const QString& why) {
    if (text.trimmed().isEmpty()) return why;
    const QString qdir = queue::queueDir(root);
    if (!writeText(unsentFeedbackPath(qdir, id), text)) return why;
    queueChanged(root);
    return QStringLiteral("%1 Your feedback wasn't delivered: it's kept on %2, and Send back fills it in to try again.")
        .arg(why, id);
}

QString DaemonServer::queueSendBackError(const QString& root, const queue::Item& it) const {
    if (it.state != queue::State::Review)
        return queue::next(it.state, queue::Event::SendBack).error;
    // Its worker gone: resumed to take the feedback, when it can be.
    if (queueWorkerPane(it).isEmpty())
        if (const QString why = queueResumeError(root, it); !why.isEmpty())
            return QStringLiteral("%1's worker has ended, so there's no one to send it back to. %2").arg(it.id, why);
    return {};
}

QString DaemonServer::queueSendBackItem(const QString& root, queue::Item& it, const QString& by, const QString& text,
                                        std::function<void(const QString&)> done) {
    const QString qdir = queue::queueDir(root);
    if (const QString e = queueSendBackError(root, it); !e.isEmpty())
        return it.state == queue::State::Review ? queueKeepFeedback(root, it.id, text, e) : e;
    if (queueWorkerPane(it).isEmpty()) {
        // Resumed first, then the feedback (queueResumeItem delivers it). Not
        // delivered (no worker could be resumed): kept for Send back to try
        // again with, and the error says so; never dropped.
        const QString id = it.id;
        queueResumeItem(root, id, by, text, [this, root, id, text, done](const QString& e) {
            const QString why = e.isEmpty() ? QString() : queueKeepFeedback(root, id, text, e);
            if (e.isEmpty()) QFile::remove(unsentFeedbackPath(queue::queueDir(root), id));
            if (done) done(why);
        });
        return {};
    }
    QFile::remove(unsentFeedbackPath(qdir, it.id));
    taskboard::Task* t = &m_tasks[it.task];
    taskboard::Worker* w = t->worker(it.workerId);
    QString error;
    if (!queue::apply(it, queue::Event::SendBack, &error)) return error;
    if (!queue::saveItem(qdir, it, &error)) return error;
    w->status = QStringLiteral("working");
    deliverMail(w->paneId, agentmail::wrap(by, text,
                                           {{QStringLiteral("task"), t->id}, {QStringLiteral("kind"), QStringLiteral("feedback")}}),
                {root, it.id, QStringLiteral("feedback"), {}});
    logToTask(*t, by, taskboard::label(*w), QStringLiteral("feedback"), text);
    if (done) done({});
    return {};
}

// --- Resume: a gone worker, in its own conversation ---------------------------------

void DaemonServer::queueRecordConversation(const QString& paneId) {
    const QString root = queueRootOf(m_parentOf.value(paneId));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(paneId, &w);
    if (!t || !w || t->done) return;
    const DaemonSession* s = findSessionByPaneId(paneId);
    if (!s) return;
    // As the lead's (queueRecordLeadConversation): what Cortland launched it
    // with, else what its own telemetry says its transcript is.
    QStringList argv;
    for (const QJsonValue& v : s->meta.value(QStringLiteral("argv")).toArray()) argv << v.toString();
    QString conversation = queue::launchConversation(argv);
    if (conversation.isEmpty()) conversation = queue::transcriptConversation(s->logPath);
    if (conversation.isEmpty()) return;
    const QString workspace = s->isSandboxed() ? s->sandboxRoot() : QString();
    const bool reviewer = w->role == QLatin1String("reviewer");
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, reviewer ? t->queueItem : w->role);
    if (!item || item->task != t->id) return;
    if (reviewer ? item->reviewer != w->id : item->workerId != w->id) return;
    QString& conv = reviewer ? item->reviewerConversation : item->workerConversation;
    QString& ws = reviewer ? item->reviewerWorkspace : item->workerWorkspace;
    if (conv == conversation && ws == workspace) return;
    conv = conversation;
    ws = workspace;
    queue::saveItem(qdir, *item);
    queueChanged(root);
}

QString DaemonServer::queueResumeError(const QString& root, const queue::Item& it, bool automatic) const {
    if (automatic && it.state != queue::State::Running)
        return QStringLiteral("%1 is %2, not running").arg(it.id, queue::stateName(it.state));
    if ((automatic || it.state == queue::State::Review || it.state == queue::State::Blocked) &&
        !queueWorkerPane(it).isEmpty())
        return QStringLiteral("%1's worker is still running: go to its pane").arg(it.id);
    if (const auto q = m_queues.constFind(root); q != m_queues.cend() && q->resuming.contains(it.id))
        return QStringLiteral("%1's worker is being resumed already").arg(it.id);
    // Automatic: the item never leaves running, so it's judged as one in
    // review would be.
    queue::Item judged = it;
    if (automatic) judged.state = queue::State::Review;
    if (const QString why = queue::resumeBlocker(judged, !it.worktree.isEmpty() && QFileInfo(it.worktree).isDir());
        !why.isEmpty())
        return why;
    // Grok's are where they were begun, in a sandbox or not (groksandbox.h).
    if (it.workerConversation.startsWith(QLatin1String("grok:")) && it.sandbox == it.workerWorkspace.isEmpty())
        return it.sandbox ? QStringLiteral("%1's worker can't be resumed: its Grok conversation was begun without a sandbox, and isn't "
                                           "there inside one. Turn off this item's sandbox, or retry it").arg(it.id)
                          : QStringLiteral("%1's worker can't be resumed: its Grok conversation was begun in a sandboxed pane, and can only "
                                           "be resumed in one. Turn on this item's sandbox, or retry it").arg(it.id);
    if (m_tasks.contains(it.task)) {
        if (m_tasks.value(it.task).done) return QStringLiteral("%1's task %2 is finished: retry it instead").arg(it.id, it.task);
    } else if (!QFileInfo::exists(QDir(taskboard::tasksDir(root, root)).filePath(it.task + QStringLiteral(".md")))) {
        return QStringLiteral("%1's task %2 is gone: retry it instead").arg(it.id, it.task);
    }
    return {};
}

taskboard::Task* DaemonServer::queueTaskOf(const QString& root, const QString& taskId, QString* file) {
    const QString path = QDir(taskboard::tasksDir(root, root)).filePath(taskId + QStringLiteral(".md"));
    if (file) *file = path;
    if (taskId.isEmpty()) return nullptr;
    if (m_tasks.contains(taskId)) return &m_tasks[taskId];
    QFile f(path);
    auto t = f.open(QIODevice::ReadOnly) ? taskboard::parse(QString::fromUtf8(f.readAll())) : std::nullopt;
    if (!t || t->id != taskId || t->done || !isQueueLead(t->leadPane)) return nullptr;
    t->file = path;
    m_tasks.insert(t->id, *t);
    pushTaskChange(&m_tasks[t->id]);
    return &m_tasks[t->id];
}

void DaemonServer::queueResumeItem(const QString& root, const QString& id, const QString& by, const QString& feedback,
                                   std::function<void(const QString&)> done, const QString& gone) {
    const bool automatic = !gone.isEmpty();
    const QString qdir = queue::queueDir(root);
    const auto item = queue::loadItem(qdir, id);
    if (!item) return done(QStringLiteral("No queue item %1").arg(id));
    if (const QString why = queueResumeError(root, *item, automatic); !why.isEmpty()) return done(why);
    // Its task, as the queue left it: from the task file when this cortlandd
    // doesn't have it (it started before a restart).
    if (QString file; !queueTaskOf(root, item->task, &file))
        return done(QStringLiteral("%1's task %2 couldn't be read back from %3: retry it instead").arg(id, item->task, file));
    const QStringList argv = queue::resumeArgv(queue::workerArgv(*item, m_config ? m_config->queueWorker() : QString()),
                                               item->workerConversation,
                                               automatic ? queue::autoResumePrompt(*item, gone) : queue::resumePrompt(*item));
    if (argv.isEmpty()) return done(QStringLiteral("No resume command for %1's worker").arg(id));
    m_queues[root].resuming.insert(id);
    m_queues[root].root = root;

    struct Prepared {
        QStringList identity;
        QString trustLog;
    };
    auto launch = std::make_shared<std::function<void(const Prepared&)>>();
    std::weak_ptr<std::function<void(const Prepared&)>> self = launch;
    const QString tab = queueTabKey(root, *item);
    *launch = [this, root, id, by, feedback, argv, tab, self, done, automatic](const Prepared& prepared) {
        QueueRunner& run = m_queues[root];
        // Beside the queue's tab being opened, as a start waits (queueStart).
        if (run.openingTabs.contains(tab)) {
            if (auto again = self.lock()) run.tabWaiters[tab] << [again, prepared] { (*again)(prepared); };
            return;
        }
        if (!prepared.trustLog.isEmpty()) qInfo("cortlandd: %s", qPrintable(prepared.trustLog));
        const QString qdir = queue::queueDir(root);
        auto fresh = queue::loadItem(qdir, id);
        // Changed meanwhile (dropped, retried, or its worker back).
        run.resuming.remove(id);
        QString why = fresh ? queueResumeError(root, *fresh, automatic) : QStringLiteral("No queue item %1").arg(id);
        if (!why.isEmpty()) return done(why);
        run.resuming.insert(id);
        const QString splitFrom = queueTabPane(root, tab);
        const bool opensTab = splitFrom.isEmpty();
        QJsonObject spawn = queueWorkerSpawn(root, *fresh, fresh->task, argv, false, prepared.identity);
        // Its name (the item's id) taken over from its previous worker's
        // pane, still on screen after its process ended.
        if (taskboard::Task* t = m_tasks.contains(fresh->task) ? &m_tasks[fresh->task] : nullptr)
            if (const taskboard::Worker* old = t->worker(fresh->workerId); old && !old->paneId.isEmpty())
                spawn[QStringLiteral("replaces")] = old->paneId;
        if (opensTab) {
            spawn[QStringLiteral("new_tab_title")] = queueTabTitle(root, tab);
            spawn[QStringLiteral("cwd")] = root;
            run.openingTabs.insert(tab);
        } else {
            spawn[QStringLiteral("split_from")] = splitFrom;
        }
        const QString taskId = fresh->task, oldWorker = fresh->workerId, oldWorkspace = fresh->workerWorkspace;
        auto* conn = new IpcConnection(
            [this, root, id, by, feedback, argv, taskId, oldWorker, oldWorkspace, opensTab, tab, done,
             automatic](const QJsonObject& resp) {
                QueueRunner& q = m_queues[root];
                if (opensTab) {
                    const QString opened = resp.value(QStringLiteral("result")).toObject()
                                               .value(QStringLiteral("pane")).toObject()
                                               .value(QStringLiteral("pane_id")).toString();
                    queueTabOpened(root, tab, opened);
                }
                q.resuming.remove(id);
                const QString qdir = queue::queueDir(root);
                taskboard::Task* t = m_tasks.contains(taskId) ? &m_tasks[taskId] : nullptr;
                if (!resp.value(QStringLiteral("ok")).toBool()) {
                    const QString why = resp.value(QStringLiteral("error")).toString();
                    if (t)
                        logToTask(*t, QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                                  QStringLiteral("%1's worker couldn't be resumed: %2").arg(id, why));
                    return done(QStringLiteral("%1's worker couldn't be resumed: %2").arg(id, why));
                }
                const QJsonObject pane = resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject();
                const QString paneId = pane.value(QStringLiteral("pane_id")).toString();
                const QString workerId = pane.value(QStringLiteral("worker")).toString();
                auto it = queue::loadItem(qdir, id);
                // Automatic: it never left running (queueWorkerGone), so no Resume event.
                if (!it || it->task != taskId || it->workerId != oldWorker ||
                    !(automatic ? it->state == queue::State::Running : queue::apply(*it, queue::Event::Resume))) {
                    // Dropped or retried while it was starting: it isn't wanted.
                    queueClosePane(paneId);
                    return done(QStringLiteral("%1 changed while its worker was resuming").arg(id));
                }
                it->workerId = workerId;
                it->started = now();
                // A new run: its time limit starts again (Resume did so already).
                if (automatic) {
                    queue::restartRun(*it, QDateTime::currentDateTimeUtc());
                    ++it->autoResumes;
                }
                queue::saveItem(qdir, *it);
                taskboard::Worker* w = t ? t->worker(workerId) : nullptr;
                const QString who = w ? taskboard::label(*w) : QStringLiteral("worker");
                const int cap = m_config ? m_config->queueAutoResume() : 0;
                const QString text =
                    automatic ? QStringLiteral("Resumed %1's worker (was %2) automatically, %3 of %4 this run, in its "
                                               "conversation %5: %6")
                                    .arg(id, oldWorker)
                                    .arg(it->autoResumes)
                                    .arg(cap)
                                    .arg(it->workerConversation, argv.last())
                              : QStringLiteral("Resumed %1's worker (was %2) in its conversation %3: %4")
                                    .arg(id, oldWorker, it->workerConversation, argv.last());
                if (t) {
                    if (taskboard::Worker* old = t->worker(oldWorker); old && old->id != workerId)
                        old->status = QStringLiteral("resumed as %1").arg(workerId);
                    logToTask(*t, by, who, QStringLiteral("resume"), text);
                }
                appendAnswer(qdir, id,
                             {{QStringLiteral("by"), by}, {QStringLiteral("kind"), QStringLiteral("resume")},
                              {QStringLiteral("text"), text}, {QStringLiteral("worker"), workerId},
                              {QStringLiteral("conversation"), it->workerConversation},
                              {QStringLiteral("automatic"), automatic}});
                // A sandboxed worker's workspace: the same as before, or you hear of it.
                if (const DaemonSession* s = findSessionByPaneId(paneId);
                    s && it->sandbox && !oldWorkspace.isEmpty() && s->isSandboxed() &&
                    QFileInfo(s->sandboxRoot()).canonicalFilePath() != QFileInfo(oldWorkspace).canonicalFilePath() && t)
                    logToTask(*t, QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                              QStringLiteral("%1's resumed worker is sandboxed in %2, not %3 as before.")
                                  .arg(id, s->sandboxRoot(), oldWorkspace));
                // The feedback goes to the new pane whatever its worker
                // record says: once resumed, it's never dropped.
                if (!feedback.isEmpty()) {
                    deliverMail(paneId, agentmail::wrap(by, feedback,
                                                        {{QStringLiteral("task"), taskId}, {QStringLiteral("kind"), QStringLiteral("feedback")}}),
                                {root, id, QStringLiteral("feedback"), {}});
                    if (t) logToTask(*t, by, who, QStringLiteral("feedback"), feedback);
                }
                if (w) w->status = QStringLiteral("working");
                if (t) saveTask(*t);
                queueRecordConversation(paneId);
                queueWatch(root);
                queueChanged(root);
                done({});
            },
            this);
        handleTask(conn, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
    };
    const bool agy = agytrust::isAgyCommand(argv);
    const QString branch = item->branch, worktreePath = item->worktree;
    inBackground(
        this,
        [root, branch, worktreePath, agy]() -> Prepared {
            Prepared p;
            p.identity = gitIdentityEnv(root);
            if (agy) p.trustLog = trustItemWorktree(root, branch, worktreePath);
            return p;
        },
        [launch](const Prepared& prepared) { (*launch)(prepared); });
}

}  // namespace cortlandd
