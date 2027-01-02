// The queue's reviewer, lead and Ask an agent (docs/queue.md). Split from
// daemonqueue.cpp; the shared helpers are in daemonqueue_p.h.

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
#include <utility>

namespace cortlandd {

using namespace daemonqueue;

// --- The reviewer ---------------------------------------------------------------------

void DaemonServer::queueStartReview(const QString& root, const QString& id) {
    if (!m_config) return;
    const QString qdir = queue::queueDir(root);
    auto it = queue::loadItem(qdir, id);
    if (!it || it->state != queue::State::Review || queue::reviewerStarted(*it)) return;
    if (!queueCanReview(*it) || !queueReviewTrusted(root, *it)) return queueReviewNotStarting(root, *it);
    QueueRunner& run = m_queues[root];
    if (run.reviewStarting.contains(id)) return;
    if (it->reviewPending.isEmpty()) {
        it->reviewPending = now(true);
        queue::saveItem(qdir, *it);
        queueChanged(root);
    }
    run.reviewStarting.insert(id);
    // What the reviewer must leave as it was, before it starts.
    const QString worktree = it->worktree, branch = it->branch, task = it->task;
    const int reported = run.reports.value(id);
    ++m_queueReviewSnaps;
    struct Start {
        TreeSnap snap;
        WeakenedScan weakened;
    };
    inBackground(
        this,
        [root, worktree, branch, base = it->baseCommit, delay = m_queueSnapDelayMs] {
            if (delay > 0) QThread::msleep(delay);
            Start s;
            s.snap = snapTree(root, worktree, branch);
            s.weakened = scanWeakened(root, base, s.snap.head);
            return s;
        },
        [this, root, id, task, reported](const Start& s) {
            const TreeSnap& snap = s.snap;
            m_queues[root].reviewStarting.remove(id);
            const QString qdir = queue::queueDir(root);
            auto fresh = queue::loadItem(qdir, id);
            if (!fresh) return;
            // Retried meanwhile: if its new run's review is pending already,
            // its start waited on this snapshot (reviewStarting), so start it now.
            if (fresh->task != task) {
                if (fresh->state == queue::State::Review && !fresh->reviewPending.isEmpty() &&
                    !queue::reviewerStarted(*fresh))
                    queueStartReview(root, id);
                return;
            }
            // Kept whoever decides: you see it too, with no reviewer.
            queueRecordWeakened(root, *fresh, reported, s.weakened);
            // You decided (queue_decide), or it's no longer in review (dropped): no review.
            if (fresh->state != queue::State::Review || fresh->reviewPending.isEmpty()) return;
            // The worker reported again meanwhile (sent back, then done): this
            // snapshot is of the round before, so take another.
            if (m_queues[root].reports.value(id) != reported) return queueStartReview(root, id);
            writeText(reviewStatePath(qdir, id),
                      QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("head"), snap.head},
                                                                  {QStringLiteral("tree"), snap.tree},
                                                                  {QStringLiteral("files"), snap.files}})
                                            .toJson(QJsonDocument::Indented)));
            queueSpawnReviewer(root, id, snap.head, snap.tree);
        });
}

void DaemonServer::queueRecordWeakened(const QString& root, queue::Item& item, int reported,
                                       const daemonqueue::WeakenedScan& scan) {
    // Of this report and base only: another's says nothing about it.
    if (item.state != queue::State::Review || item.baseCommit != scan.base || m_queues[root].reports.value(item.id) != reported) return;
    queue::recordWeakened(item, scan.head, scan.found, scan.note);
    queue::saveItem(queue::queueDir(root), item);
    queueChanged(root);
}

void DaemonServer::queueScanWeakened(const QString& root, const QString& id) {
    const auto it = queue::loadItem(queue::queueDir(root), id);
    // One being reviewed is scanned as its review starts (queueStartReview).
    if (!it || it->state != queue::State::Review || queue::reviewing(*it)) return;
    const QString task = it->task;
    const int reported = m_queues[root].reports.value(id);
    inBackground(
        this,
        [root, base = it->baseCommit, branch = it->branch] {
            const QString head = branch.isEmpty() ? QString()
                                                  : git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"),
                                                               QStringLiteral("--quiet"), QStringLiteral("refs/heads/") + branch})
                                                        .out.trimmed();
            return scanWeakened(root, base, head);
        },
        [this, root, id, task, reported](const WeakenedScan& scan) {
            auto fresh = queue::loadItem(queue::queueDir(root), id);
            if (fresh && fresh->task == task) queueRecordWeakened(root, *fresh, reported, scan);
        });
}

void DaemonServer::queueSpawnReviewer(const QString& root, const QString& id, const QString& head,
                                      const QString& tree) {
    if (!m_config) return;
    const QString qdir = queue::queueDir(root);
    auto it = queue::loadItem(qdir, id);
    // Only the review that's starting: not one you stopped meanwhile
    // (queue_decide clears review_pending), nor one already spawned.
    if (!it || it->state != queue::State::Review || queue::reviewerStarted(*it) || it->reviewPending.isEmpty()) return;
    if (!queueCanReview(*it) || !queueReviewTrusted(root, *it)) return queueReviewNotStarting(root, *it);
    taskboard::Task& t = m_tasks[it->task];
    const taskboard::Worker* worker = t.worker(it->workerId);
    const QStringList argv = queue::reviewerArgv(*it, m_config->queueReviewer(), m_config->queueWorker(), cliInstalled);
    if (argv.isEmpty()) return queueReviewNotStarting(root, *it);
    if (const QString why = queue::sandboxAgentError(it->sandbox, {argv}); !why.isEmpty())
        return queueReviewerCantStart(root, *it, why);
    if (!queueHasWindow()) return queueHoldReview(root, *it);
    m_queues[root].reviewWaiting.remove(id);
    queueCloseStrayReviewers();
    // The worker's evidence folder, read-only (made now for a run from before
    // there was one: a mount needs a folder). Never a link's target.
    // Below its worker, in the queue's tab; else beside another worker
    // there; else it opens the tab (after any other pane opening it now, so
    // it splits beside that one rather than opening a second tab).
    QString splitFrom;
    if (const DaemonSession* s = findSessionByPaneId(worker->paneId); s && !s->exited && !s->paneless && windowForSession(s))
        splitFrom = worker->paneId;
    const QString tab = queueTabKey(root, *it);
    if (splitFrom.isEmpty()) splitFrom = queueTabPane(root, tab);
    QueueRunner& run = m_queues[root];
    if (splitFrom.isEmpty() && run.openingTabs.contains(tab)) {
        // Only for this review's start: not once it's stopped and another
        // round's is pending (that one queues its own head and tree).
        run.tabWaiters[tab] << [this, root, id, head, tree, pending = it->reviewPending] {
            const auto cur = queue::loadItem(queue::queueDir(root), id);
            if (!cur || cur->reviewPending != pending) return;
            queueSpawnReviewer(root, id, head, tree);
        };
        return;
    }
    const bool opensTab = splitFrom.isEmpty();
    if (opensTab) run.openingTabs.insert(tab);
    QString evidence = queue::evidenceDir(qdir, id);
    if (!QDir().mkpath(evidence) || QFileInfo(evidence).isSymLink()) evidence.clear();

    // A fresh round: its verdict comes with queue_verdict.
    it->reviewRound += 1;
    it->reviewPending.clear();
    it->reviewStarted = now(true);
    it->reviewHead = head;
    it->reviewTree = tree;
    it->reviewer.clear();
    it->reviewModel = queue::reviewerModel(argv);
    it->verdict.clear();
    it->verdictText.clear();
    it->verdictGiven.clear();
    it->verdictHeld.clear();
    it->followups.clear();
    queue::saveItem(qdir, *it);
    queue::noteTimelineEvent(qdir, id, {{QStringLiteral("event"), QStringLiteral("review_started")}});
    const QString mode = queue::reviewModeName(queue::reviewModeOf(*it, m_config->queueReview()));
    logToTask(t, QStringLiteral("Cortland"), QString(), QStringLiteral("review"),
              QStringLiteral("Checks passed: review %1 of %2 by an agent (%3, review: %4).")
                  .arg(it->reviewRound)
                  .arg(it->id, argv.join(QLatin1Char(' ')), mode));

    QJsonObject spawn{{QStringLiteral("action"), QStringLiteral("task_spawn")},
                      {QStringLiteral("task"), t.id},
                      {QStringLiteral("role"), QStringLiteral("reviewer")},
                      {QStringLiteral("text"), queue::reviewerPart(*it, checksSummary(qdir, *it), evidence)},
                      {QStringLiteral("done_when"), queue::reviewerDoneWhen(*it)},
                      {QStringLiteral("command"), QJsonArray::fromStringList(argv)},
                      {QStringLiteral("brief"), true},
                      {QStringLiteral("worktree"), it->branch},
                      {QStringLiteral("direction"), QStringLiteral("down")},
                      {QStringLiteral("sandbox"), it->sandbox},
                      {QStringLiteral("sandbox_trust"), true},
                      // It runs git itself, and must review the commits that ship.
                      {QStringLiteral("env"), QJsonArray::fromStringList(gitguard::realCommitsEnv())},
                      // The worker's evidence, to look at, not change.
                      {QStringLiteral("sandbox_ro"),
                       evidence.isEmpty() ? QJsonArray{taskboard::tasksDir(root, root)}
                                          : QJsonArray{taskboard::tasksDir(root, root), evidence}}};
    if (splitFrom.isEmpty()) {
        spawn[QStringLiteral("new_tab_title")] = queueTabTitle(root, tab);
        spawn[QStringLiteral("cwd")] = root;
    } else {
        spawn[QStringLiteral("split_from")] = splitFrom;
    }
    // The item's worktree, in the queue's repository: never one in whatever
    // folder the (sandboxed) worker it's split beside has moved to.
    spawn[QStringLiteral("worktree_repo")] = root;
    const QString taskId = t.id, started = it->reviewStarted;
    auto* conn = new IpcConnection(
        [this, root, id, taskId, opensTab, started, tab](const QJsonObject& resp) {
            const QJsonObject pane =
                resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject();
            if (opensTab) queueTabOpened(root, tab, pane.value(QStringLiteral("pane_id")).toString());
            // Its pane may have opened all the same, its window gone before
            // saying so: nobody's reviewer, whatever becomes of the review.
            if (!resp.value(QStringLiteral("ok")).toBool()) queueCloseStrayReviewers();
            const QString qdir = queue::queueDir(root);
            auto fresh = queue::loadItem(qdir, id);
            if (!fresh || fresh->task != taskId || !queue::reviewerStarted(*fresh) || fresh->reviewStarted != started) {
                // Stopped while its pane opened (you decided, retried or
                // dropped it): the pane it just opened closes too.
                if (!resp.value(QStringLiteral("ok")).toBool()) return;
                const QString paneId = pane.value(QStringLiteral("pane_id")).toString();
                if (m_tasks.contains(taskId)) {
                    taskboard::Task& t = m_tasks[taskId];
                    if (taskboard::Worker* rw = t.worker(pane.value(QStringLiteral("worker")).toString())) {
                        rw->status = QStringLiteral("stopped");
                        logToTask(t, QStringLiteral("Cortland"), taskboard::label(*rw), QStringLiteral("review"),
                                  QStringLiteral("Review stopped: its review ended while its pane opened."));
                        saveTask(t);
                    }
                }
                if (!paneId.isEmpty()) queueClosePane(paneId);
                queueChanged(root);
                return;
            }
            if (resp.value(QStringLiteral("no_window")).toBool() || resp.value(QStringLiteral("window_closed")).toBool()) {
                // Its window went as its pane opened: the same review, not
                // started yet. It waits for a window, or starts in another.
                fresh->reviewRound = qMax(0, fresh->reviewRound - 1);
                fresh->reviewStarted.clear();
                fresh->reviewModel.clear();
                fresh->reviewPending = now(true);
                queue::saveItem(qdir, *fresh);
                if (m_shuttingDown) return;  // the next cortlandd starts it
                if (!queueHasWindow()) queueHoldReview(root, *fresh);
                else queueStartPendingReview(root, id);
                return;
            }
            if (!resp.value(QStringLiteral("ok")).toBool()) {
                queueReviewerCantStart(root, *fresh, resp.value(QStringLiteral("error")).toString());
                return;
            }
            const QString workerId = pane.value(QStringLiteral("worker")).toString();
            // Its verdict may have come first (it can, for a quick one).
            if (fresh->reviewer.isEmpty() && !workerId.isEmpty()) {
                fresh->reviewer = workerId;
                queue::saveItem(qdir, *fresh);
            }
            queueRecordConversation(pane.value(QStringLiteral("pane_id")).toString());
            queueChanged(root);
        },
        this);
    if (!agytrust::isAgyCommand(argv)) {
        handleTask(conn, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        queueChanged(root);
        return;
    }
    queueChanged(root);
    // An agy reviewer: the item's worktree trusted for agy first (whatever the
    // worker was), off the event loop. A review stopped meanwhile closes the
    // pane as it opens (above).
    QPointer<IpcConnection> cptr(conn);
    inBackground(
        this, [root, branch = it->branch, wt = it->worktree] { return trustItemWorktree(root, branch, wt); },
        [this, cptr, spawn, root, splitFrom](const QString& log) {
            if (!log.isEmpty()) qInfo("cortlandd: %s", qPrintable(log));
            // The window it was to open in may have gone meanwhile; split from
            // a pane in none, it would start with no pane.
            const DaemonSession* beside = splitFrom.isEmpty() ? nullptr : findSessionByPaneId(splitFrom);
            if (cptr && beside && !beside->exited && !windowForSession(beside)) {
                cptr->reply({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), QStringLiteral("Window disconnected")},
                             {QStringLiteral("window_closed"), true}});
                return;
            }
            if (cptr) handleTask(cptr, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        });
}

void DaemonServer::queueHoldReview(const QString& root, const queue::Item& item) {
    QueueRunner& run = m_queues[root];
    if (run.reviewWaiting.contains(item.id)) return;
    run.reviewWaiting.insert(item.id);
    queue::noteTimelineEvent(queue::queueDir(root), item.id, {{QStringLiteral("event"), QStringLiteral("review_held")}});
    qInfo("queue %s: %s's review waits for a window to show its reviewer", qPrintable(root), qPrintable(item.id));
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QString(), QStringLiteral("review"),
                  QStringLiteral("%1's review waits: no Cortland window is open to show its reviewer. It starts once one is.")
                      .arg(item.id));
    queueChanged(root);
}

void DaemonServer::queueStartPendingReview(const QString& root, const QString& id) {
    const auto it = queue::loadItem(queue::queueDir(root), id);
    if (!it || it->state != queue::State::Review || it->reviewPending.isEmpty() || queue::reviewerStarted(*it)) return;
    // Read back from its task file after a restart: this cortlandd loads
    // only tasks with a live session.
    queueTaskOf(root, it->task);
    // A gone reviewer's replacement goes by the snapshot its review started
    // with (queueReviewerGone).
    if (it->reviewRestarted && !it->reviewHead.isEmpty())
        return queueSpawnReviewer(root, id, it->reviewHead, it->reviewTree);
    queueStartReview(root, id);
}

void DaemonServer::queueRunHeldReviews(int tries) {
    if (!queueHasWindow()) return;  // the next one to attach comes here
    bool again = false;
    const QStringList roots = m_queues.keys();
    for (const QString& root : roots) {
        const QSet<QString> ids = m_queues[root].reviewWaiting;
        for (const QString& id : ids) {
            const auto it = queue::loadItem(queue::queueDir(root), id);
            // Its reviewer opens below its worker: a window just opened is
            // still putting its panes back.
            const DaemonSession* s = it ? findSessionByPaneId(queueWorkerPane(*it)) : nullptr;
            if (s && !s->paneless && !windowForSession(s, false) && tries > 0) {
                again = true;
                continue;
            }
            m_queues[root].reviewWaiting.remove(id);
            queueStartPendingReview(root, id);
            queueChanged(root);
        }
    }
    if (again) QTimer::singleShot(500, this, [this, tries] { queueRunHeldReviews(tries - 1); });
}

bool DaemonServer::queueStrayReviewer(const DaemonSession& s) const {
    if (s.exited) return false;
    // The first line of the brief it was started with (taskboard::brief).
    static const QRegularExpression first(QStringLiteral("^You are worker (\\S+) \\(reviewer\\) on task ([^\\s,]+),"));
    const auto m = first.match(s.meta.value(QStringLiteral("argv")).toArray().last().toString());
    if (!m.hasMatch()) return false;
    // One that's opening is its task's worker already (task_spawn); it's
    // taken off when the pane's window goes (handleSplitOrSpawn).
    if (const auto t = m_tasks.constFind(m.captured(2)); t != m_tasks.cend())
        return isQueueLead(t->leadPane) &&
               std::none_of(t->workers.cbegin(), t->workers.cend(), [&](const taskboard::Worker& w) { return w.id == m.captured(1); });
    // Dropped or retried since: the task has left memory.
    const EvictedTask* gone = evictedTask(m.captured(2));
    return gone && isQueueLead(gone->leadPane) && !gone->workerIds.contains(m.captured(1));
}

void DaemonServer::queueCloseStrayReviewers() {
    QStringList strays;
    for (const DaemonSession* s : std::as_const(m_sessions))
        if (queueStrayReviewer(*s)) strays << s->paneId();
    for (const QString& pane : std::as_const(strays)) {
        qInfo("cortlandd: queue: closing pane %s: its reviewer isn't any review's", qPrintable(pane));
        queueClosePane(pane);
    }
}

bool DaemonServer::agentDrivesQueueReviewer(const DaemonSession* caller, const DaemonSession* target) const {
    if (!caller || !target || caller == target) return false;
    const taskboard::Worker* w = nullptr;
    const taskboard::Task* t = taskOfWorkerConst(target->paneId(), &w);
    if (!t || !w || !taskboard::isQueueReviewer(*t, *w)) return false;
    const bool agent = (caller->agent && caller->agent->state() != AgentStateDetector::Idle) ||
                       taskOfWorkerConst(caller->paneId()) != nullptr;
    return agent;
}

void DaemonServer::queueVerdict(IpcConnection* conn, const QJsonObject& r, const QString& callerPane) {
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = callerPane.isEmpty() ? nullptr : taskOfWorker(callerPane, &w);
    if (!t || !w || !isQueueLead(t->leadPane) || w->role != QLatin1String("reviewer") || t->queueItem != id ||
        latestReviewer(*t) != w) {
        conn->reply(qFail(QStringLiteral("A verdict comes only from the pane of %1's reviewer (the agent Cortland "
                                         "starts to review it once its checks pass)")
                              .arg(id.isEmpty() ? QStringLiteral("the item") : id)));
        return;
    }
    const QString root = queueRootOf(t->leadPane);
    const QString qdir = queue::queueDir(root);
    QString why;
    auto item = queue::loadItem(qdir, id, &why);
    if (!item) return conn->reply(qFail(why));
    if (item->task != t->id || (!item->reviewer.isEmpty() && item->reviewer != w->id))
        return conn->reply(qFail(QStringLiteral("You aren't reviewing %1's current run").arg(id)));
    if (!queue::reviewerStarted(*item))
        return conn->reply(qFail(!item->verdict.isEmpty() && item->state == queue::State::Review
                                     ? QStringLiteral("%1 has its verdict already").arg(id)
                                     : QStringLiteral("%1 isn't waiting for a review (it's %2)")
                                           .arg(id, queue::stateName(item->state))));
    const auto verdict = queue::verdictFromName(r.value(QStringLiteral("verdict")).toString());
    if (!verdict) return conn->reply(qFail(QStringLiteral("The verdict is accept, follow_ups, send_back or needs_you")));
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    if (text.isEmpty())
        return conn->reply(qFail(*verdict == queue::Verdict::SendBack
                                     ? QStringLiteral("send_back needs your feedback for the worker")
                                     : QStringLiteral("The verdict needs its text: a sign-off (what you judged, any "
                                                      "concern), or what the person must decide")));
    if (text.size() > 20000) return conn->reply(qFail(QStringLiteral("Keep the verdict's text under 20000 characters")));
    if (*verdict == queue::Verdict::FollowUps) {
        const QList<queue::Item> items = queue::loadItems(qdir);
        const QStringList added = queue::followupsOf(*item, [&](const QString& fid) -> const queue::Item* {
            for (const queue::Item& x : items)
                if (x.id == fid) return &x;
            return nullptr;
        });
        if (added.isEmpty())
            return conn->reply(qFail(QStringLiteral("follow_ups: add each follow-up first, with cortland-ctl queue add "
                                                    "--fix-of %1 \"<what's left>\", then give the verdict. If all of it is known "
                                                    "already, so none was added, give accept and name what has it")
                                         .arg(id)));
    }
    // Its list, if it gave one: what's wrong in it is said, and stops nothing.
    std::optional<queue::Claims> claims;
    if (const QJsonValue v = r.value(QStringLiteral("claims")); !v.isUndefined()) claims = queue::parseClaims(qdir, id, v.toString());
    // Acted on only if the reviewer left the branch and worktree as they
    // were when its review started.
    QueueRunner& run = m_queues[root];
    if (run.verdicts.contains(id)) return conn->reply(qFail(QStringLiteral("%1 has its verdict already").arg(id)));
    run.verdicts.insert(id);
    const QString by = taskboard::label(*w), workerId = w->id, taskId = t->id;
    const QString worktree = item->worktree, branch = item->branch;
    const QString headBefore = item->reviewHead, treeBefore = item->reviewTree;
    // The review this verdict is for: one stopped and started again meanwhile isn't it.
    const QString started = item->reviewStarted;
    const int round = item->reviewRound;
    const QJsonObject filesBefore =
        QJsonDocument::fromJson(readText(reviewStatePath(qdir, id)).toUtf8()).object().value(QStringLiteral("files")).toObject();
    QPointer<IpcConnection> reply(conn);
    struct Change {
        TreeSnap now;
        int newCommits = 0;
    };
    inBackground(
        this,
        [root, worktree, branch, headBefore, delay = m_queueSnapDelayMs] {
            Change c;
            if (delay > 0) QThread::msleep(delay);
            c.now = snapTree(root, worktree, branch);
            if (!headBefore.isEmpty() && !c.now.head.isEmpty() && c.now.head != headBefore) {
                const Git n = git(root, {QStringLiteral("rev-list"), QStringLiteral("--count"),
                                         headBefore + QStringLiteral("..") + c.now.head});
                if (n.ok) c.newCommits = n.out.trimmed().toInt();
            }
            return c;
        },
        [this, reply, root, id, taskId, workerId, by, headBefore, treeBefore, filesBefore, started, round,
         verdict = *verdict, text, claims](const Change& c) {
            m_queues[root].verdicts.remove(id);
            const QString qdir = queue::queueDir(root);
            auto fresh = queue::loadItem(qdir, id);
            if (!fresh || fresh->task != taskId || !queue::reviewerStarted(*fresh) || fresh->reviewStarted != started ||
                fresh->reviewRound != round) {
                if (reply) reply->reply(qFail(QStringLiteral("%1 isn't waiting for a review any more (you acted first)").arg(id)));
                return;
            }
            if (fresh->reviewer.isEmpty()) fresh->reviewer = workerId;
            QStringList files;
            for (auto i = c.now.files.begin(); i != c.now.files.end(); ++i)
                if (filesBefore.value(i.key()) != i.value()) files << i.key();
            for (auto i = filesBefore.begin(); i != filesBefore.end(); ++i)
                if (!c.now.files.contains(i.key())) files << i.key();
            files.removeDuplicates();
            const QString changed = queue::reviewerChange(headBefore, c.now.head, treeBefore, c.now.tree, c.newCommits, files);
            // An agent doesn't accept weakened tests (docs/queue.md, "Weakened
            // tests"), unless the spec allows them as the person approved it.
            QString held;
            if (changed.isEmpty() && (verdict == queue::Verdict::Accept || verdict == queue::Verdict::FollowUps) &&
                queue::reviewModeOf(*fresh, m_config ? m_config->queueReview() : QString()) == queue::ReviewMode::Accept &&
                !(queue::allowsWeakenedTests(*fresh) && queue::privilegedTrusted(queue::TrustStore(), root, *fresh)))
                held = queue::weakenedHold(*fresh, c.now.head);
            const QJsonObject list = claims ? claims->kept : QJsonObject();
            QJsonObject out;
            fresh->verdictGiven = queue::verdictName(verdict);
            if (!held.isEmpty() || !changed.isEmpty()) fresh->verdictHeld = queue::heldBecause(*fresh, !changed.isEmpty(), files);
            if (!held.isEmpty()) {
                // The reviewer's words go in last, as they are ('%' and all).
                const QString whole = (fresh->weakenedFound.isEmpty()
                                           ? QStringLiteral("It couldn't be checked for weakened tests")
                                           : QStringLiteral("It weakens tests")) +
                                      QStringLiteral(", so its verdict (%1) isn't acted on.\n\n")
                                          .arg(queue::verdictLabel(queue::verdictName(verdict))) +
                                      text + QStringLiteral("\n\n") + held;
                out = queueApplyVerdict(root, *fresh, queue::Verdict::NeedsYou, whole, by, held, QString(), list, text);
            } else if (changed.isEmpty()) {
                out = queueApplyVerdict(root, *fresh, verdict, text, by, QString(), c.now.head, list);
            } else {
                QString reason = changed;
                reason[0] = reason[0].toUpper();
                const QString whole = QStringLiteral("%1, so its verdict (%2) isn't acted on.\n\n%3")
                                          .arg(reason, queue::verdictLabel(queue::verdictName(verdict)), text);
                out = queueApplyVerdict(root, *fresh, queue::Verdict::NeedsYou, whole, by, changed, QString(), list, text);
                out[QStringLiteral("changed")] = changed;
            }
            if (claims) queue::noteClaims(out, *claims);
            if (reply) reply->reply(qOk(out));
        });
}

QJsonObject DaemonServer::queueApplyVerdict(const QString& root, queue::Item& item, queue::Verdict verdict,
                                            const QString& text, const QString& by, const QString& forYou,
                                            const QString& head, const QJsonObject& claims, const QString& said) {
    const QString qdir = queue::queueDir(root);
    const queue::ReviewMode mode = queue::reviewModeOf(item, m_config ? m_config->queueReview() : QString());
    const int maxRounds = m_config ? m_config->queueMaxReviewRounds() : 2;
    const int round = qMax(1, item.reviewRound);
    const QList<queue::Item> items = queue::loadItems(qdir);
    item.verdict = queue::verdictName(verdict);
    item.verdictText = queue::shortReason(text, 2000);
    if (item.verdictGiven.isEmpty()) item.verdictGiven = QStringLiteral("none");  // Cortland's own, not a reviewer's
    item.followups = queue::followupsOf(item, [&](const QString& fid) -> const queue::Item* {
        for (const queue::Item& x : items)
            if (x.id == fid) return &x;
        return nullptr;
    });
    queue::saveItem(qdir, item);

    // The follow-ups start as drafts, or ready ([queue] followups).
    QStringList readied;
    // Only on a follow_ups verdict that's acted on: not a reviewer that changed
    // the worktree, nor one that sent it back or left it to you.
    if (m_config && m_config->queueFollowupsReady() && forYou.isEmpty() && verdict == queue::Verdict::FollowUps) {
        const bool hasChecks = repoHasChecks(root, m_config);
        for (const QString& fid : item.followups) {
            auto f = queue::loadItem(qdir, fid);
            if (!f || f->state != queue::State::Draft || !queue::canMarkReady(*f, hasChecks) ||
                !queueSandboxAgentError(*f).isEmpty())
                continue;
            queue::apply(*f, queue::Event::MarkReady);
            if (queue::saveItem(qdir, *f)) readied << fid;
        }
    }

    // The reviewer's work is done: its verdict in the task, its pane closed.
    taskboard::Task* t = m_tasks.contains(item.task) ? &m_tasks[item.task] : nullptr;
    QString reviewerPane;
    if (t) {
        taskboard::Worker* rw = item.reviewer.isEmpty() ? nullptr : t->worker(item.reviewer);
        if (rw) m_queues[root].reviewNudged.remove(rw->id);  // this review's reminder only
        if (rw) {
            rw->status = QStringLiteral("reviewed");
            reviewerPane = rw->paneId;
        }
        QString line = QStringLiteral("Verdict, review %1 (review: %2): %3.")
                           .arg(round)
                           .arg(queue::reviewModeName(mode), queue::verdictLabel(item.verdict));
        if (!item.followups.isEmpty())
            line += QStringLiteral(" Follow-ups: %1%2.")
                        .arg(item.followups.join(QStringLiteral(", ")),
                             readied.isEmpty() ? QStringLiteral(" (drafts)") : QStringLiteral(" (marked ready)"));
        logToTask(*t, by, QStringLiteral("lead"), QStringLiteral("verdict"), line + QStringLiteral("\n\n") + text);
    }
    if (!reviewerPane.isEmpty())
        QTimer::singleShot(400, this, [this, reviewerPane] { queueClosePane(reviewerPane); });

    // As far as [queue] review lets it go.
    queue::ReviewDecision d = forYou.isEmpty() ? queue::decideReview(verdict, mode, round, maxRounds)
                                               : queue::ReviewDecision{queue::ReviewAction::ForYou, forYou};
    QString acted = QStringLiteral("for_you");
    QJsonArray reviews = readReviews(qdir, item.id);
    // Past the automatic rounds, a send back is the lead's to decide first,
    // while it has send backs of its own left and can be asked.
    QString leadMovedTo;
    if (d.action == queue::ReviewAction::ForYou && forYou.isEmpty() && verdict == queue::Verdict::SendBack &&
        round > maxRounds && !queue::leadOf(item).isEmpty() && queueSendBackError(root, item).isEmpty()) {
        const int leadSent = queue::leadSendBacks(reviews);
        if (queue::verdictForLead(verdict, mode, round, maxRounds, leadSent)) {
            const queue::LeadRoute route = queue::routeToLead(item, queueLeadPane(item, queueWorkerPane(item)));
            leadMovedTo = route.movedTo;
            if (route.toLead) acted = QStringLiteral("for_lead");
            else item.leadNote = route.why;
        } else if (leadSent > 0 && (mode == queue::ReviewMode::SendBack || mode == queue::ReviewMode::Accept)) {
            d.why = leadSent == 1 ? QStringLiteral("the lead sent it back once already; the next round is yours")
                                  : QStringLiteral("the lead sent it back %1 times already; the next round is yours").arg(leadSent);
            item.leadNote = (leadSent == 1 ? QStringLiteral("The lead sent it back once already. Its note: ")
                                           : QStringLiteral("The lead sent it back %1 times already. Its last note: ").arg(leadSent)) +
                            queue::shortReason(queue::lastLeadNote(reviews), queue::kLeadNoteMax);
        }
        if (!item.leadNote.isEmpty()) queue::saveItem(qdir, item);
    }
    if (d.action == queue::ReviewAction::SendBack) {
        // A gone worker is resumed for it; if that fails later, it's yours.
        const QString iid = item.id;
        auto resumed = [this, root, iid](const QString& e) {
            if (e.isEmpty()) return;
            const auto x = queue::loadItem(queue::queueDir(root), iid);
            if (!x || x->state != queue::State::Review) return;
            if (m_tasks.contains(x->task))
                logToTask(m_tasks[x->task], QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                          QStringLiteral("The reviewer sent it back, but its worker couldn't be resumed: %1").arg(e));
            queueNeedsYou(root, *x, {}, QStringLiteral("review"),
                          QStringLiteral("Sent back by the reviewer, but its worker couldn't be resumed: %1").arg(e));
        };
        if (const QString e = queueSendBackItem(root, item, by, text, resumed); e.isEmpty()) acted = QStringLiteral("sent_back");
        else d = {queue::ReviewAction::ForYou, e};
    } else if (d.action == queue::ReviewAction::Accept) {
        // The commit reviewed: the branch as the verdict came, which the
        // reviewer left as its review found it (else it wouldn't be acted on).
        if (const QString e = queueAcceptItem(root, item, by, text, head.isEmpty() ? item.reviewHead : head); e.isEmpty())
            acted = QStringLiteral("accepted");
        else d = {queue::ReviewAction::ForYou, e};
    }
    const QString workerPane = t && t->worker(item.workerId) ? t->worker(item.workerId)->paneId : QString();
    if (acted == QLatin1String("for_you")) {
        if (t)
            logToTask(*t, QStringLiteral("Cortland"), QString(), QStringLiteral("review"),
                      QStringLiteral("For you: %1.").arg(d.why) +
                          (item.leadNote.isEmpty() ? QString() : QLatin1Char(' ') + item.leadNote + QLatin1Char('.')));
        queueNeedsYou(root, item, workerPane, QStringLiteral("review"),
                      QStringLiteral("Reviewed by agent: %1. %2").arg(queue::verdictLabel(item.verdict), item.verdictText));
    }

    // Its history, whole: the drawer's, and Send back's feedback.
    QJsonObject entry{{QStringLiteral("round"), round},
                      {QStringLiteral("verdict"), queue::verdictName(verdict)},
                      {QStringLiteral("label"), queue::verdictLabel(queue::verdictName(verdict))},
                      {QStringLiteral("text"), text},
                      {QStringLiteral("by"), by},
                      {QStringLiteral("mode"), queue::reviewModeName(mode)},
                      {QStringLiteral("action"), acted},
                      {QStringLiteral("at"), now()}};
    for (auto c = claims.begin(); c != claims.end(); ++c) entry[c.key()] = c.value();  // claims, not_shown
    if (!item.reviewModel.isEmpty()) entry[QStringLiteral("review_model")] = item.reviewModel;
    if (acted == QLatin1String("for_you")) entry[QStringLiteral("why")] = d.why;
    if (!forYou.isEmpty()) entry[QStringLiteral("not_acted_on")] = true;
    if (!said.isEmpty()) entry[QStringLiteral("said")] = said;
    if (!item.followups.isEmpty()) entry[QStringLiteral("followups")] = QJsonArray::fromStringList(item.followups);
    if (!readied.isEmpty()) entry[QStringLiteral("readied")] = QJsonArray::fromStringList(readied);
    reviews << entry;
    writeText(reviewsPath(qdir, item.id), QString::fromUtf8(QJsonDocument(reviews).toJson(QJsonDocument::Indented)));
    if (acted == QLatin1String("for_lead")) queueAskVerdict(root, item, leadMovedTo);
    if (t) saveTask(*t);
    queueChanged(root);
    queueTick(root);

    QJsonObject out{{QStringLiteral("id"), item.id},
                    {QStringLiteral("verdict"), queue::verdictName(verdict)},
                    {QStringLiteral("action"), acted},
                    {QStringLiteral("state"), queue::stateName(item.state)}};
    if (acted == QLatin1String("for_you")) out[QStringLiteral("note")] = QStringLiteral("For the person: %1").arg(d.why);
    if (acted == QLatin1String("for_lead")) out[QStringLiteral("note")] = QStringLiteral("For the item's lead: it decides first");
    if (!item.followups.isEmpty()) out[QStringLiteral("followups")] = QJsonArray::fromStringList(item.followups);
    return out;
}

void DaemonServer::queueStopReview(const QString& root, queue::Item& item, const QString& why) {
    if (m_tasks.contains(item.task)) {
        taskboard::Task& t = m_tasks[item.task];
        // Spawned (its pane may still be opening: it closes when it does,
        // in queueSpawnReviewer). Only starting: there's no reviewer yet,
        // and the latest one is an earlier round's.
        if (taskboard::Worker* rw = queue::reviewerStarted(item) ? latestReviewer(t) : nullptr) {
            m_queues[root].reviewNudged.remove(rw->id);
            rw->status = QStringLiteral("stopped");
            logToTask(t, QStringLiteral("Cortland"), taskboard::label(*rw), QStringLiteral("review"),
                      QStringLiteral("Review stopped: %1.").arg(why));
            queueClosePane(rw->paneId);
        } else {
            logToTask(t, QStringLiteral("Cortland"), QString(), QStringLiteral("review"),
                      QStringLiteral("Review stopped before its reviewer started: %1.").arg(why));
        }
    }
    m_queues[root].reviewWaiting.remove(item.id);
    item.reviewPending.clear();
    item.reviewStarted.clear();
    item.reviewer.clear();
    item.reviewModel.clear();
}

QString DaemonServer::queueSandboxAgentError(const queue::Item& item) const {
    if (!m_config) return {};
    QList<QStringList> commands{queue::workerArgv(item, m_config->queueWorker())};
    // No reviewer runs with review off.
    if (queue::reviewModeOf(item, m_config->queueReview()) != queue::ReviewMode::Off)
        commands << queue::reviewerArgv(item, m_config->queueReviewer(), m_config->queueWorker());
    return queue::sandboxAgentError(item.sandbox, commands);
}

void DaemonServer::queueReviewerCantStart(const QString& root, queue::Item& item, const QString& why) {
    item.reviewPending.clear();
    item.verdict = queue::verdictName(queue::Verdict::NeedsYou);
    item.verdictText = QStringLiteral("The reviewer couldn't start: %1").arg(why);
    item.verdictGiven = QStringLiteral("none");
    item.reviewModel.clear();  // no agent reviewed it
    queue::saveItem(queue::queueDir(root), item);
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QString(), QStringLiteral("review"), item.verdictText);
    queueNeedsYou(root, item, QString(), QStringLiteral("review"), item.verdictText);
}

bool DaemonServer::queueCanReview(const queue::Item& item) const {
    if (!m_config || queue::reviewModeOf(item, m_config->queueReview()) == queue::ReviewMode::Off) return false;
    const auto t = m_tasks.constFind(item.task);
    if (t == m_tasks.cend() || t->done) return false;
    return std::any_of(t->workers.cbegin(), t->workers.cend(),
                       [&](const taskboard::Worker& w) { return w.id == item.workerId; });
}

// A reviewer runs only with what you approved (queue::privilegedTrusted):
// review_by or review edited in the file since it started means no agent
// review, and the item is yours, saying why.
bool DaemonServer::queueReviewTrusted(const QString& root, queue::Item& item) {
    QString why;
    if (queue::privilegedTrusted(queue::TrustStore(), root, item, &why)) return true;
    item.reason = QStringLiteral("no agent review: %1").arg(why);
    if (item.reviewPending.isEmpty()) {
        queue::saveItem(queue::queueDir(root), item);
        queueChanged(root);
    }
    return false;
}

void DaemonServer::queueReviewNotStarting(const QString& root, queue::Item& item) {
    if (item.reviewPending.isEmpty()) return;
    item.reviewPending.clear();
    queue::saveItem(queue::queueDir(root), item);
    queueChanged(root);
}

void DaemonServer::queueReviewerEvent(const QString& root, taskboard::Task& t, taskboard::Worker& w,
                                      const QJsonObject& event) {
    // A reviewer found gone and replaced already (queueReviewerGone): its
    // late exit isn't its replacement's.
    if (w.status == QLatin1String("gone")) return;
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, t.queueItem);
    // Only the current review's reviewer counts; an earlier one's exit
    // (its pane closed after its verdict) doesn't.
    if (!item || item->task != t.id || !queue::reviewerStarted(*item) || latestReviewer(t) != &w ||
        (!item->reviewer.isEmpty() && item->reviewer != w.id))
        return;
    // Its verdict is in, being checked against the worktree (queueVerdict's
    // snapshot): that verdict decides, not an exit or a turn's end meanwhile.
    if (m_queues[root].verdicts.contains(item->id)) return;
    if (item->reviewer.isEmpty()) item->reviewer = w.id;
    const QString type = event.value(QStringLiteral("type")).toString();
    const QString label = taskboard::label(w);
    auto remind = [&](const QString& why) {
        const QString text = QStringLiteral("%1 Give your verdict on %2 with cortland-ctl queue verdict %2 "
                                            "accept|follow_ups|send_back|needs_you \"<text>\".")
                                 .arg(why, item->id);
        w.status = QStringLiteral("working");
        deliverMail(w.paneId, agentmail::wrap(QStringLiteral("Cortland"), text,
                                              {{QStringLiteral("task"), t.id}, {QStringLiteral("kind"), QStringLiteral("review")}}));
        logToTask(t, QStringLiteral("Cortland"), label, QStringLiteral("review"), text);
    };
    if (type == QLatin1String("report")) {
        remind(QStringLiteral("A report isn't a verdict."));
        return;
    }
    if (type == QLatin1String("question")) {
        // What it can't settle is the person's.
        QString question;
        for (auto e = t.log.crbegin(); e != t.log.crend(); ++e)
            if (e->kind == QLatin1String("question") && e->from == label) {
                question = e->text.trimmed();
                break;
            }
        item->verdictGiven = queue::verdictName(queue::Verdict::NeedsYou);
        queueApplyVerdict(root, *item, queue::Verdict::NeedsYou,
                          QStringLiteral("The reviewer asks: %1").arg(question.isEmpty() ? QStringLiteral("(no text)") : question),
                          label);
        return;
    }
    const int code = event.value(QStringLiteral("exit_code")).toInt();
    if ((type == QLatin1String("exit") && code > 0) ||
        (type == QLatin1String("agent_state") && event.value(QStringLiteral("state")).toString() == QLatin1String("done"))) {
        // Stopped by a host its sandbox refused: a reminder or another reviewer
        // would only meet the same.
        if (const QString host = queueRefusedHost(w.paneId); !host.isEmpty()) {
            queueApplyVerdict(root, *item, queue::Verdict::NeedsYou,
                              QStringLiteral("%1: %2. The reviewer stopped before its verdict because its sandbox refused that "
                                             "host, which allow_hosts in config.toml doesn't list. Add it there and send the "
                                             "item back for a fresh review, or review it yourself.")
                                  .arg(QLatin1String(queue::kSandboxReason), host),
                              QStringLiteral("Cortland"));
            return;
        }
    }
    if (type == QLatin1String("exit")) {
        queueReviewerGone(root, *item,
                          code < 0 ? QStringLiteral("The reviewer ended without a verdict.")
                                   : QStringLiteral("The reviewer exited (code %1) without a verdict.").arg(code),
                          QString());
        return;
    }
    if (type == QLatin1String("agent_state")) {
        const QString state = event.value(QStringLiteral("state")).toString();
        QueueRunner& run = m_queues[root];
        if (state == QLatin1String("done")) {
            // Its turn ended without a verdict: once a reminder, then yours.
            if (!run.reviewNudged.contains(w.id)) {
                run.reviewNudged.insert(w.id);
                remind(QStringLiteral("Your turn ended without a verdict."));
            } else {
                queueApplyVerdict(root, *item, queue::Verdict::NeedsYou,
                                  QStringLiteral("The reviewer's turn ended twice without a verdict: read its pane."),
                                  QStringLiteral("Cortland"));
            }
        } else if (state == QLatin1String("ready")) {
            // Still the reviewer's (not in Needs you): it's the prompt in its
            // pane that waits on you, not the item.
            queueNeedsYou(root, *item, w.paneId, QStringLiteral("reviewer_prompt"),
                          QStringLiteral("The reviewer is waiting at a prompt in its pane (%1): answer it there.")
                              .arg(shortIdOf(w.paneId)));
        }
    }
}

void DaemonServer::queueSweepGoneReviewers(const QString& root) {
    QueueRunner& run = m_queues[root];
    for (queue::Item& it : queue::loadItems(queue::queueDir(root))) {
        if (!queue::reviewerStarted(it)) continue;
        // Its verdict's being checked, or its review's starting: not gone.
        if (run.verdicts.contains(it.id) || run.reviewStarting.contains(it.id)) continue;
        const QDateTime started = QDateTime::fromString(it.reviewStarted, Qt::ISODateWithMs);
        const bool before = !started.isValid() || started.toMSecsSinceEpoch() < m_queueSinceMs;
        // Spawned by this cortlandd and its pane not open yet: the spawn's
        // reply records it, or says why it couldn't start.
        if (!before && it.reviewer.isEmpty()) continue;
        const taskboard::Worker* rw = nullptr;
        if (m_tasks.contains(it.task))
            rw = it.reviewer.isEmpty() ? latestReviewer(m_tasks[it.task]) : m_tasks[it.task].worker(it.reviewer);
        // Started by this cortlandd, its reviewer unknown here: nothing to tell it by.
        if (!before && !rw) continue;
        const DaemonSession* s = rw ? findSessionByPaneId(rw->paneId) : nullptr;
        if (s && !s->exited) continue;
        if (before)
            queueReviewerGone(root, it, QStringLiteral("The reviewer stopped: Cortland restarted before its verdict."),
                              QStringLiteral("the reviewer stopped: Cortland restarted"),
                              QStringLiteral(" Review it yourself, or send it back for a fresh review."));
        else
            queueReviewerGone(root, it, QStringLiteral("The reviewer's pane closed before its verdict."),
                              QStringLiteral("the reviewer's pane closed"));
    }
}

void DaemonServer::queueReviewerGone(const QString& root, queue::Item& item, const QString& verdictText,
                                     const QString& forYou, const QString& yours) {
    // Review starts from the diff, so a fresh reviewer needs no resume: once a
    // review, and only one that can start (what you approved, its task here,
    // review not off). Its task is read back from its task file after a
    // restart: this cortlandd loads only tasks with a live session.
    taskboard::Task* t = nullptr;
    const bool replace = !item.reviewRestarted && queue::privilegedTrusted(queue::TrustStore(), root, item, nullptr) &&
                         (t = queueTaskOf(root, item.task)) && queueCanReview(item);
    if (!replace) {
        const QString text = item.reviewRestarted
                                 ? verdictText + QStringLiteral(" It was the fresh reviewer, started once already "
                                                                "after the first one was gone.")
                                 : verdictText;
        queueApplyVerdict(root, item, queue::Verdict::NeedsYou, text + yours, QStringLiteral("Cortland"), forYou);
        return;
    }
    // Nothing can show its pane: it waits for a window (the sweep, queueWindowAttached).
    if (!queueHasWindow()) return;
    if (taskboard::Worker* rw = item.reviewer.isEmpty() ? latestReviewer(*t) : t->worker(item.reviewer)) {
        m_queues[root].reviewNudged.remove(rw->id);
        rw->status = QStringLiteral("gone");
        logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*rw), QStringLiteral("review"),
                  QStringLiteral("%1 A fresh reviewer starts on review %2 of %3.")
                      .arg(verdictText)
                      .arg(qMax(1, item.reviewRound))
                      .arg(item.id));
    }
    item.reviewRestarted = true;
    item.reviewStarted.clear();
    item.reviewer.clear();
    item.reviewModel.clear();
    item.reviewerConversation.clear();
    item.reviewerWorkspace.clear();
    // The same review, not another round: queueSpawnReviewer counts it again.
    item.reviewRound = qMax(0, item.reviewRound - 1);
    item.reviewPending = now(true);
    queue::saveItem(queue::queueDir(root), item);
    saveTask(*t);
    queueChanged(root);
    // From the snapshot its review started with: the fresh reviewer must
    // leave the branch and worktree as they were then, too.
    queueSpawnReviewer(root, item.id, item.reviewHead, item.reviewTree);
}

// --- The lead (docs/queue.md, "The lead") -------------------------------------------

QString DaemonServer::queueWorkerPane(const queue::Item& item) const {
    if (item.task.isEmpty() || !m_tasks.contains(item.task)) return {};
    for (const taskboard::Worker& w : m_tasks[item.task].workers) {
        if (w.id != item.workerId) continue;
        const DaemonSession* s = findSessionByPaneId(w.paneId);
        return s && !s->exited ? w.paneId : QString();
    }
    return {};
}

queue::LeadPane DaemonServer::queueLeadPane(const queue::Item& item, const QString& workerPane) const {
    const QString leadPane = queue::leadOf(item);
    const DaemonSession* s = leadPane.isEmpty() ? nullptr : findSessionByPaneId(leadPane);
    queue::LeadPane lp;
    lp.live = s && !s->exited && leadPane != workerPane;
    lp.agent = lp.live && s->runsAgent();
    if (!lp.live) lp.sameConversation = queueSameConversation(item, workerPane);
    return lp;
}

QJsonObject DaemonServer::queueLeadJson(const QString& root, const queue::Item& item) const {
    const QString lead = queue::leadOf(item);
    if (lead.isEmpty()) return {};
    const queue::LeadPane lp = queueLeadPane(item, queueWorkerPane(item));
    const queue::LeadRoute route = queue::routeToLead(item, lp);
    const bool moved = !route.movedTo.isEmpty();
    const QString pane = moved ? route.movedTo : lead;
    QJsonObject o{{QStringLiteral("pane"), pane},
                  {QStringLiteral("label"), senderLabel(pane)},
                  {QStringLiteral("open"), lp.live || moved},
                  {QStringLiteral("agent"), route.toLead}};
    if (moved) o[QStringLiteral("moved")] = true;
    if (const NewLead* n = queueStartingLead(root, lead); n && !moved) {
        if (!n->pane.isEmpty()) {
            const DaemonSession* s = findSessionByPaneId(n->pane);
            o[QStringLiteral("pane")] = n->pane;
            o[QStringLiteral("label")] = senderLabel(n->pane);
            o[QStringLiteral("open")] = true;
            o[QStringLiteral("agent")] = s && !s->exited && s->runsAgent();
        }
        o[QStringLiteral("starting")] =
            QJsonObject{{QStringLiteral("step"), n->pane.isEmpty() ? QStringLiteral("gathering") : QStringLiteral("reading")},
                        {QStringLiteral("discussion"), n->discussion},
                        {QStringLiteral("items"), n->items},
                        {QStringLiteral("since"), n->since}};
    } else if (!route.toLead) {
        o[QStringLiteral("new_lead")] = true;
    }
    return o;
}

void DaemonServer::queueWatchLeads(const QString& root, const QJsonArray& items) {
    QHash<QString, QueueRunner::LeadSeen> now;
    bool changed = false;
    QueueRunner& run = m_queues[root];
    for (const QJsonValue& v : items) {
        const queue::Item it = queue::leadItem(v.toObject());
        const QString key = QStringList{it.lead, it.leadConversation, it.leadWorkspace}.join(QLatin1Char('\n'));
        if (now.contains(key)) continue;
        const QJsonObject o = queueLeadJson(root, it);
        // Another window was told otherwise.
        if (const auto was = run.leads.constFind(key); was != run.leads.cend() && was->told != o) changed = true;
        now.insert(key, {it, o});
    }
    run.leads = now;
    if (changed) queueChanged(root);
    if (!now.isEmpty()) queueStartLeadWatch();
}

void DaemonServer::queueStartLeadWatch() {
    if (!m_queueLeadWatch) {
        m_queueLeadWatch = new QTimer(this);
        m_queueLeadWatch->setInterval(1000);
        connect(m_queueLeadWatch, &QTimer::timeout, this, [this] { queueCheckLeads(); });
    }
    if (!m_queueLeadWatch->isActive()) m_queueLeadWatch->start();
}

void DaemonServer::queueCheckLeads() {
    // Nobody to tell: the next queue_list starts it again.
    const bool heard = !m_clients.isEmpty() || !m_subscribers.isEmpty();
    bool any = false;
    QStringList changed;
    for (auto r = m_queues.begin(); r != m_queues.end(); ++r) {
        if (!heard) r->leads.clear();
        bool moved = false;
        for (QueueRunner::LeadSeen& seen : r->leads) {
            any = true;
            const QJsonObject o = queueLeadJson(r.key(), seen.item);
            if (o == seen.told) continue;
            seen.told = o;
            moved = true;
        }
        if (moved) changed << r.key();
    }
    // The headers' too, while a window shows them.
    if (!m_windows.isEmpty()) {
        for (const QueueRunner& q : std::as_const(m_queues)) any = any || !q.led.isEmpty();
        queuePushLed();
    }
    if (!any) m_queueLeadWatch->stop();
    for (const QString& root : std::as_const(changed)) queueChanged(root);
}

void DaemonServer::queueReadLed(const QString& root) {
    if (!m_queues.contains(root)) return;
    QueueRunner& run = m_queues[root];
    if (run.ledReading) {
        run.ledAgain = true;
        return;
    }
    run.ledReading = true;
    inBackground(
        this,
        [qdir = queue::queueDir(root)] {
            const QList<queue::Item> items = queue::loadItems(qdir);
            QList<queue::Stack> stacks;
            QSet<QString> seen;
            for (const queue::Item& it : items) {
                if (it.stack.isEmpty() || seen.contains(it.stack) || queue::leadOf(it).isEmpty()) continue;
                seen.insert(it.stack);
                if (const auto st = queue::loadStack(qdir, it.stack)) stacks << *st;
            }
            QHash<QString, QString> titles;
            for (const queue::Item& it : items)
                if (it.state != queue::State::Done && it.state != queue::State::Dropped) titles.insert(it.id, it.title);
            return std::pair(queue::ledItems(items, stacks), titles);
        },
        [this, root](const std::pair<QJsonArray, QHash<QString, QString>>& read) {
            const QJsonArray& led = read.first;
            QueueRunner& run = m_queues[root];
            run.ledReading = false;
            run.led = led;
            run.titles = read.second;
            if (!led.isEmpty() && !m_windows.isEmpty()) queueStartLeadWatch();
            queuePushLed();
            agentWorkSoon();
            if (std::exchange(run.ledAgain, false)) queueReadLed(root);
        });
}

QJsonArray DaemonServer::queueLedNow() const {
    QJsonArray out;
    if (!m_config || !m_config->queueEnabled()) return out;
    QStringList roots = m_queues.keys();
    roots.sort();  // the same order each time: it's compared
    for (const QString& root : std::as_const(roots)) {
        for (const QJsonValue& v : m_queues.constFind(root)->led) {
            QJsonObject o = v.toObject();
            const queue::Item it = queue::leadItem(o.take(QStringLiteral("_lead")).toObject());
            const QJsonObject lead = queueLeadJson(root, it);
            if (!lead.value(QStringLiteral("open")).toBool()) continue;
            o[QStringLiteral("root")] = root;
            o[QStringLiteral("lead")] = lead.value(QStringLiteral("pane"));
            o[QStringLiteral("lead_label")] = lead.value(QStringLiteral("label"));
            if (const QString pane = queueWorkerPane(it); !pane.isEmpty()) o[QStringLiteral("pane")] = pane;
            out << o;
        }
    }
    return out;
}

void DaemonServer::queuePushLed() {
    const QJsonArray now = queueLedNow();
    if (now == m_queueLedTold) return;
    m_queueLedTold = now;
    agentWorkSoon();
    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("queue_leads")}, {QStringLiteral("leads"), now}});
}

void DaemonServer::queueLookForQueues() {
    if (!m_config || !m_config->queueEnabled()) return;
    if (!m_queueLook) {
        m_queueLook = new QTimer(this);
        m_queueLook->setSingleShot(true);
        m_queueLook->setInterval(500);
        connect(m_queueLook, &QTimer::timeout, this, [this] {
            QStringList dirs;
            for (const DaemonSession* s : std::as_const(m_sessions)) {
                if (s->exited) continue;
                const QString dir = s->currentCwd();
                if (!dir.startsWith(QLatin1Char('/')) || m_queueLooked.contains(dir)) continue;
                m_queueLooked.insert(dir);
                dirs << dir;
            }
            if (dirs.isEmpty()) return;
            inBackground(
                this,
                [dirs] {
                    QStringList roots;
                    for (const QString& dir : dirs)
                        if (const QString root = mainRoot(dir); !root.isEmpty() && !roots.contains(root) &&
                                                                QFileInfo(queue::queueDir(root)).isDir())
                            roots << root;
                    return roots;
                },
                [this](const QStringList& roots) {
                    if (!m_config || !m_config->queueEnabled()) return;
                    for (const QString& root : roots)
                        if (!m_queues.contains(root)) queueWatch(root);
                });
        });
    }
    if (!m_queueLook->isActive()) m_queueLook->start();
}

void DaemonServer::queueAskVerdict(const QString& root, queue::Item& item, const QString& movedTo) {
    const QString qdir = queue::queueDir(root);
    if (!movedTo.isEmpty()) queueMoveLead(root, item, movedTo, {});
    const QString askPane = queue::leadOf(item);
    item.leadAsked = now(true);
    item.leadDelivered.clear();
    item.leadNote.clear();
    queue::saveItem(qdir, item);
    const QJsonArray reviews = readReviews(qdir, item.id);
    QString from = QStringLiteral("reviewer");
    for (const QJsonValue& v : reviews)
        if (!v.toObject().value(QStringLiteral("verdict")).toString().isEmpty())
            from = v.toObject().value(QStringLiteral("by")).toString();
    const bool mayAccept =
        queue::reviewModeOf(item, m_config ? m_config->queueReview() : QString()) == queue::ReviewMode::Accept;
    QList<QPair<QString, QString>> attrs{{QStringLiteral("queue"), item.id}, {QStringLiteral("kind"), QStringLiteral("verdict")}};
    if (!item.task.isEmpty()) attrs.prepend({QStringLiteral("task"), item.task});
    deliverMail(askPane,
                agentmail::wrap(from,
                                queue::leadVerdict(item, reviews, readText(queue::reportPath(qdir, item.id)), mayAccept,
                                                   queue::questionKey(item.leadAsked)),
                                attrs, queue::kLeadVerdictMax),
                {root, item.id, QStringLiteral("verdict"), item.leadAsked});
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QStringLiteral("lead"), QStringLiteral("note"),
                  QStringLiteral("The verdict went to the stack's lead (pane %1) first.").arg(shortIdOf(askPane)));
    if (m_queueClock && !m_queueClock->isActive()) m_queueClock->start();
    queueChanged(root);
}

void DaemonServer::queueCheckLead(const QString& root, queue::Item& item, const QDateTime& nowUtc) {
    const DaemonSession* lead = findSessionByPaneId(queue::leadOf(item));
    if (!lead || lead->exited)
        queueLeadFallback(root, item, QStringLiteral("The lead's pane closed before it answered"),
                          QStringLiteral("fallback"), QStringLiteral("Cortland"));
    else if (const QString why = queue::leadTimeoutReason(item, nowUtc, m_config ? m_config->queueLeadTimeout() : QString());
             !why.isEmpty())
        queueLeadFallback(root, item, why, QStringLiteral("fallback"), QStringLiteral("Cortland"));
}

void DaemonServer::queueRouteQuestion(const QString& root, queue::Item& item, const QString& workerPane,
                                      const QString& question, bool yours) {
    const QString qdir = queue::queueDir(root);
    queue::LeadRoute route = queue::routeQuestion(item, queueLeadPane(item, workerPane));
    if (yours && route.toLead)
        route = {false, QStringLiteral("Not asked the lead: the worker's last question was already yours"), {}};
    if (!route.toLead) {
        if (!route.why.isEmpty()) {
            item.leadNote = route.why;
            queue::saveItem(qdir, item);
            appendAnswer(qdir, item.id,
                         {{QStringLiteral("by"), QStringLiteral("Cortland")}, {QStringLiteral("kind"), QStringLiteral("fallback")},
                          {QStringLiteral("text"), route.why}, {QStringLiteral("question"), question},
                          {QStringLiteral("question_at"), queueOpenQuestion(item).second}});
            if (m_tasks.contains(item.task))
                logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                          route.why + QLatin1Char('.'));
        }
        queueNeedsYou(root, item, workerPane);
        return;
    }
    if (!route.movedTo.isEmpty()) queueMoveLead(root, item, route.movedTo, question);
    const QString askPane = queue::leadOf(item);
    // The lead's turn: no card, no notification; the item says so.
    // To the ms: it tells this question's message from the last one's, which
    // may still wait for the lead (mailStillWanted).
    item.leadAsked = now(true);
    item.leadDelivered.clear();
    queue::saveItem(qdir, item);
    QList<QPair<QString, QString>> attrs{{QStringLiteral("queue"), item.id}, {QStringLiteral("kind"), QStringLiteral("question")}};
    if (!item.task.isEmpty()) attrs.prepend({QStringLiteral("task"), item.task});
    // Typed in once the lead is at its prompt with nothing in its input box;
    // until its agent takes it, the item says it's on its way (lead_delivered).
    const QString key = queue::questionKey(queueOpenQuestion(item).second);
    deliverMail(askPane, agentmail::wrap(senderLabel(workerPane), queue::leadQuestion(item, question, key), attrs),
                {root, item.id, QStringLiteral("question"), item.leadAsked});
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QStringLiteral("lead"), QStringLiteral("note"),
                  QStringLiteral("The question went to the stack's lead (pane %1) first.").arg(shortIdOf(askPane)));
    if (m_queueClock && !m_queueClock->isActive()) m_queueClock->start();
    queueChanged(root);
}

void DaemonServer::queueRecordLeadConversation(const QString& leadPane, QString& conversation,
                                               QString& workspace) const {
    // Cortland's own: what it launched the pane with; else what the lead's
    // own telemetry says its transcript is. The lead is who it says it is
    // here; another pane takes over only by its launch (queueSameConversation).
    conversation.clear();
    workspace.clear();
    const QString pane = leadPane.trimmed();
    if (pane.isEmpty() || pane.compare(QLatin1String(queue::kNoLead), Qt::CaseInsensitive) == 0) return;
    const DaemonSession* s = findSessionByPaneId(pane);
    if (!s || s->exited) return;
    QStringList argv;
    for (const QJsonValue& v : s->meta.value(QStringLiteral("argv")).toArray()) argv << v.toString();
    conversation = queue::launchConversation(argv);
    if (conversation.isEmpty()) conversation = queue::transcriptConversation(s->logPath);
    if (!conversation.isEmpty() && s->isSandboxed()) workspace = s->sandboxRoot();
}

QStringList DaemonServer::queueSameConversation(const queue::Item& item, const QString& workerPane) const {
    QStringList out;
    if (item.leadConversation.isEmpty()) return out;
    const QString old = queue::leadOf(item);
    for (const DaemonSession* s : m_sessions) {
        if (!s || s->exited || !s->runsAgent()) continue;
        const QString pane = s->paneId();
        if (pane.isEmpty() || pane == old || pane == workerPane || out.contains(pane)) continue;
        // A worker's or reviewer's pane (of any task) never leads.
        if (taskOfWorkerConst(pane)) continue;
        // A sandboxed lead's conversation stays in its workspace.
        if (!item.leadWorkspace.isEmpty() && (!s->isSandboxed() || s->sandboxRoot() != item.leadWorkspace)) continue;
        // Only what Cortland launched the pane with counts, never what the
        // pane reports about itself.
        QStringList argv;
        for (const QJsonValue& v : s->meta.value(QStringLiteral("argv")).toArray()) argv << v.toString();
        if (queue::launchConversation(argv) == item.leadConversation) out << pane;
    }
    return out;
}

void DaemonServer::queueMoveLead(const QString& root, queue::Item& item, const QString& to, const QString& question) {
    const QString qdir = queue::queueDir(root);
    const QString from = queue::leadOf(item);
    auto rebind = [&](queue::Item& x) {
        if (queue::leadOf(x) != from) return false;
        x.lead = to;
        return true;
    };
    rebind(item);
    queue::saveItem(qdir, item);
    // The stack and its unfinished items that had the same lead.
    if (!item.stack.isEmpty()) {
        if (auto st = queue::loadStack(qdir, item.stack); st && st->lead.trimmed() == from) {
            st->lead = to;
            queue::saveStack(qdir, *st);
        }
        for (queue::Item& x : queue::loadItems(qdir)) {
            if (x.id == item.id || x.stack != item.stack) continue;
            if (x.state == queue::State::Done || x.state == queue::State::Dropped) continue;
            if (rebind(x)) queue::saveItem(qdir, x);
        }
    }
    const QString text = queue::leadMovedText(shortIdOf(from), shortIdOf(to));
    appendAnswer(qdir, item.id,
                 {{QStringLiteral("by"), QStringLiteral("Cortland")}, {QStringLiteral("kind"), QStringLiteral("lead_moved")},
                  {QStringLiteral("text"), text}, {QStringLiteral("question"), question},
                  {QStringLiteral("from"), from}, {QStringLiteral("to"), to}});
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QStringLiteral("lead"), QStringLiteral("note"),
                  text);
}

QString DaemonServer::queueLeadPaneError(const QString& want, QString* pane) const {
    const QString w = want.trimmed();
    if (w.isEmpty()) return QStringLiteral("set-lead needs a pane (anything pane commands take), or none");
    if (w.compare(QLatin1String(queue::kNoLead), Qt::CaseInsensitive) == 0) {
        *pane = QLatin1String(queue::kNoLead);
        return {};
    }
    QString err;
    const QString id = panenames::resolve(w, paneDirectory(nullptr, nullptr), &err);
    if (id.isEmpty()) return QStringLiteral("No pane %1: %2").arg(w, err);
    const DaemonSession* s = findSessionByPaneId(id);
    if (!s || s->exited) return QStringLiteral("Pane %1 is closed").arg(w);
    // A worker's or reviewer's pane (of any task) never leads, as for a
    // conversation's new pane (queueSameConversation).
    const taskboard::Worker* tw = nullptr;
    if (const taskboard::Task* t = taskOfWorkerConst(id, &tw))
        return QStringLiteral("Pane %1 is %2 of task %3: a task's worker or reviewer can't lead")
            .arg(w, tw ? taskboard::label(*tw) : QStringLiteral("a worker"), t->id);
    if (!s->runsAgent()) return QStringLiteral("No agent runs in pane %1: the lead is an agent's pane").arg(w);
    *pane = id;
    return {};
}

QJsonArray DaemonServer::queueLeadCandidates() const {
    QJsonArray out;
    for (const DaemonSession* s : orderedSessions()) {
        if (!s || s->exited || !s->runsAgent()) continue;
        const QString pane = s->paneId();
        if (pane.isEmpty() || taskOfWorkerConst(pane)) continue;
        QString tab = s->tabTitle();
        if (tab.isEmpty() && !s->tabId().isEmpty()) tab = m_tabTitles.value(s->tabId());
        QJsonObject o{{QStringLiteral("pane"), pane}, {QStringLiteral("label"), senderLabel(pane)},
                      {QStringLiteral("short_id"), shortIdOf(pane)}};
        if (!tab.isEmpty()) o[QStringLiteral("tab")] = tab;
        out << o;
    }
    return out;
}

QJsonObject DaemonServer::queueSetLead(const QString& root, const QString& id, const QString& to) {
    const QString qdir = queue::queueDir(root);
    QString why;
    std::optional<queue::Stack> st;
    QList<queue::Item> items;
    auto unfinished = [](const queue::Item& x) {
        return x.state != queue::State::Done && x.state != queue::State::Dropped;
    };
    if (queue::isStackId(id)) {
        st = queue::loadStack(qdir, id, &why);
        if (!st) return qFail(why.isEmpty() ? QStringLiteral("No queue stack %1").arg(id) : why);
    } else if (queue::isItemId(id)) {
        auto it = queue::loadItem(qdir, id, &why);
        if (!it) return qFail(why.isEmpty() ? QStringLiteral("No queue item %1").arg(id) : why);
        if (!it->stack.isEmpty()) {
            st = queue::loadStack(qdir, it->stack, &why);
            if (!st) return qFail(why.isEmpty() ? QStringLiteral("No queue stack %1").arg(it->stack) : why);
        } else {
            if (!unfinished(*it))
                return qFail(QStringLiteral("%1 is %2: nothing of it is left to lead").arg(id, queue::stateName(it->state)));
            items << *it;
        }
    } else {
        return qFail(QStringLiteral("queue set-lead needs an item id (q…) or a stack id (s…)"));
    }
    if (st)
        for (const queue::Item& x : queue::loadItems(qdir))
            if (x.stack == st->id && unfinished(x)) items << x;

    QJsonObject out{{QStringLiteral("id"), id}, {QStringLiteral("lead"), to}};
    if (st) out[QStringLiteral("stack")] = st->id;
    const QString e = queueGiveLead(root, st ? QList<queue::Stack>{*st} : QList<queue::Stack>{}, items, to, &out);
    return e.isEmpty() ? qOk(out) : qFail(e);
}

QString DaemonServer::queueGiveLead(const QString& root, QList<queue::Stack> stacks, QList<queue::Item> items, const QString& to,
                                    QJsonObject* out) {
    const QString qdir = queue::queueDir(root);
    QString conversation, workspace;
    queueRecordLeadConversation(to, conversation, workspace);
    const bool none = to == QLatin1String(queue::kNoLead);
    auto paneText = [this](const QString& p) {
        return p.isEmpty() || p == QLatin1String(queue::kNoLead) ? QStringLiteral("none") : shortIdOf(p);
    };
    QString error;
    // The conversation it was planned in stays known, whoever leads next.
    auto give = [&](auto& x) {
        if (x.lead.trimmed() != to && x.leadDiscussion.isEmpty()) x.leadDiscussion = x.leadConversation;
        x.lead = to;
        x.leadConversation = conversation;
        x.leadWorkspace = workspace;
    };
    for (queue::Stack& st : stacks) {
        give(st);
        if (!queue::saveStack(qdir, st, &error)) return error;
    }
    QJsonArray moved, asked, yours;
    QList<queue::Item> reask;
    for (queue::Item& x : items) {
        const QString from = queue::leadOf(x);
        const QString was = from.isEmpty() ? QStringLiteral("none") : from;
        give(x);
        if (!queue::saveItem(qdir, x, &error)) return error;
        if (was == to) continue;
        moved << x.id;
        const QString text = queue::leadMovedText(paneText(from), paneText(to), QStringLiteral("set by you"));
        appendAnswer(qdir, x.id,
                     {{QStringLiteral("by"), QStringLiteral("you")}, {QStringLiteral("kind"), QStringLiteral("lead_moved")},
                      {QStringLiteral("text"), text}, {QStringLiteral("from"), was}, {QStringLiteral("to"), to}});
        if (taskboard::Task* t = queueTaskOf(root, x.task))
            logToTask(*t, QStringLiteral("you"), QStringLiteral("lead"), QStringLiteral("note"), text);
        // A question the old lead has (lead_asked): it can't answer it any
        // more, so it goes to the new lead, or to you. One that's already
        // yours (it fell back, or there was no lead) stays yours.
        if (x.state == queue::State::Blocked && queue::blockedKind(x) == QLatin1String("question") &&
            !x.leadAsked.isEmpty())
            reask << x;
        // So is a verdict it has.
        else if (x.state == queue::State::Review && queue::leadHas(x))
            reask << x;
    }
    for (queue::Item& x : reask) {
        if (none) {
            queueLeadFallback(root, x, QStringLiteral("Not asked the lead: you set the lead to none"),
                              QStringLiteral("fallback"), QStringLiteral("Cortland"));
            yours << x.id;
            continue;
        }
        if (x.state == queue::State::Review) {
            const queue::LeadRoute route = queue::routeToLead(x, queueLeadPane(x, queueWorkerPane(x)));
            if (route.toLead) queueAskVerdict(root, x, route.movedTo);
            else queueLeadFallback(root, x, route.why, QStringLiteral("fallback"), QStringLiteral("Cortland"));
            (x.leadAsked.isEmpty() ? yours : asked) << x.id;
            continue;
        }
        const QString question = [&] {
            const QString q = queueOpenQuestion(x).first;
            return q.isEmpty() ? x.reason : q;
        }();
        x.leadAsked.clear();
        queueRouteQuestion(root, x, queueWorkerPane(x), question);
        (x.leadAsked.isEmpty() ? yours : asked) << x.id;
    }
    queueChanged(root);
    (*out)[QStringLiteral("moved")] = moved;
    if (!conversation.isEmpty()) (*out)[QStringLiteral("lead_conversation")] = conversation;
    if (!asked.isEmpty()) (*out)[QStringLiteral("asked")] = asked;
    if (!yours.isEmpty()) (*out)[QStringLiteral("yours")] = yours;
    return {};
}

void DaemonServer::queueLeadFallback(const QString& root, queue::Item& item, const QString& note, const QString& kind,
                                     const QString& by, const QString& text, const QString& reply) {
    if (item.state == queue::State::Review) return queueVerdictFallback(root, item, note, kind, text, reply);
    const QString qdir = queue::queueDir(root);
    const auto [question, questionAt] = queueOpenQuestion(item);
    item.leadAsked.clear();
    item.leadDelivered.clear();
    item.leadNote = note;
    queue::saveItem(qdir, item);
    // Which question it's about: the drawer shows an escalation as the lead's
    // advice on that question only (queueLeadAdvice).
    QJsonObject entry{{QStringLiteral("by"), by}, {QStringLiteral("kind"), kind},
                      {QStringLiteral("text"), text.isEmpty() ? note : text}};
    if (!reply.isEmpty()) entry[QStringLiteral("reply")] = reply;
    if (!question.isEmpty()) entry[QStringLiteral("question")] = question;
    if (!questionAt.isEmpty()) entry[QStringLiteral("question_at")] = questionAt;
    appendAnswer(qdir, item.id, entry);
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], by == QLatin1String("lead") ? QStringLiteral("lead") : QStringLiteral("Cortland"),
                  QStringLiteral("you"), kind == QLatin1String("escalate") ? QStringLiteral("escalate") : QStringLiteral("note"),
                  (text.isEmpty() ? note + QLatin1Char('.') : text) +
                      (reply.isEmpty() ? QString() : QStringLiteral("\n\nProposed reply, not sent: ") + reply));
    queueNeedsYou(root, item, queueWorkerPane(item));
}

void DaemonServer::queueLeadReviewed(const QString& root, const queue::Item& item, int round, const QString& action,
                                     const QString& text, const QString& reply) {
    const QString qdir = queue::queueDir(root);
    QJsonArray reviews = readReviews(qdir, item.id);
    QJsonObject entry{{QStringLiteral("round"), round},
                      {QStringLiteral("verdict"), QString()},
                      {QStringLiteral("label"), QStringLiteral("lead")},
                      {QStringLiteral("text"), text},
                      {QStringLiteral("by"), QStringLiteral("lead")},
                      {QStringLiteral("action"), action},
                      {QStringLiteral("at"), now()}};
    if (!reply.isEmpty()) entry[QStringLiteral("reply")] = reply;
    reviews << entry;
    writeText(reviewsPath(qdir, item.id), QString::fromUtf8(QJsonDocument(reviews).toJson(QJsonDocument::Indented)));
}

void DaemonServer::queueVerdictFallback(const QString& root, queue::Item& item, const QString& note, const QString& kind,
                                        const QString& text, const QString& reply) {
    const QString qdir = queue::queueDir(root);
    const bool escalated = kind == QLatin1String("escalate");
    item.leadAsked.clear();
    item.leadDelivered.clear();
    item.leadNote = note;
    // Before the item says it's yours, so whoever looks then finds the lead's note.
    if (escalated) {
        queueLeadReviewed(root, item, qMax(1, item.reviewRound), QStringLiteral("lead_escalated"), text, reply);
    } else {
        // Not decided by the lead after all: that verdict was left for you.
        QJsonArray reviews = readReviews(qdir, item.id);
        for (qsizetype i = reviews.size() - 1; i >= 0; --i) {
            QJsonObject o = reviews.at(i).toObject();
            if (o.value(QStringLiteral("action")).toString() != QLatin1String("for_lead")) continue;
            o[QStringLiteral("action")] = QStringLiteral("for_you");
            o[QStringLiteral("why")] = note;
            reviews[i] = o;
            writeText(reviewsPath(qdir, item.id), QString::fromUtf8(QJsonDocument(reviews).toJson(QJsonDocument::Indented)));
            break;
        }
    }
    queue::saveItem(qdir, item);
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], escalated ? QStringLiteral("lead") : QStringLiteral("Cortland"), QStringLiteral("you"),
                  escalated ? QStringLiteral("escalate") : QStringLiteral("note"),
                  (escalated ? text : note + QLatin1Char('.')) +
                      (reply.isEmpty() ? QString() : QStringLiteral("\n\nProposed feedback, not sent: ") + reply));
    queueNeedsYou(root, item, queueWorkerPane(item), QStringLiteral("review"),
                  QStringLiteral("Reviewed by agent: %1. %2").arg(queue::verdictLabel(item.verdict), item.verdictText));
}

void DaemonServer::queueLeadDecide(IpcConnection* conn, const QString& action, const QString& id, const QString& text,
                                   const QString& reply, const QString& key, const QString& root, queue::Item item) {
    if (item.state != queue::State::Review)
        return conn->reply(qFail(QStringLiteral("%1 has no verdict waiting on you (it's %2)").arg(id, queue::stateName(item.state))));
    if (!queue::leadHas(item))
        return conn->reply(qFail(queue::reviewing(item)
                                     ? QStringLiteral("%1 has no verdict waiting on you (an agent is reviewing it)").arg(id)
                                     : QStringLiteral("%1's verdict is the person's now (%2)")
                                           .arg(id, item.leadNote.isEmpty() ? QStringLiteral("it went to them") : item.leadNote)));
    if (key != queue::questionKey(item.leadAsked))
        return conn->reply(qFail(key.isEmpty() ? QStringLiteral("Reply to %1's verdict with the command its message gives "
                                                                "(--for <key>)").arg(id)
                                               : QStringLiteral("That key isn't for the verdict %1 waits on now: reply with the "
                                                                "command that verdict's message gives").arg(id)));
    if (action == QLatin1String("queue_escalate")) {
        queueLeadFallback(root, item, QStringLiteral("The lead escalated: %1").arg(queue::shortReason(text, queue::kLeadNoteMax)),
                          QStringLiteral("escalate"), QStringLiteral("lead"), text, reply);
        return conn->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("escalated"), true},
                                {QStringLiteral("note"),
                                 reply.isEmpty() ? QStringLiteral("It's the person's now, with your note")
                                                 : QStringLiteral("It's the person's now, with your note and the feedback you "
                                                                  "propose: they edit it and send it. The worker doesn't "
                                                                  "get it from you.")}}));
    }
    if (m_queues[root].updating.contains(id))
        return conn->reply(qFail(QStringLiteral("%1 is being updated onto its base: try again once that's done").arg(id)));
    const int round = qMax(1, item.reviewRound);
    if (action == QLatin1String("queue_send_back")) {
        // Its one reply: the turn is over before the worker is resumed, if it's gone.
        item.leadAsked.clear();
        item.leadDelivered.clear();
        queue::saveItem(queue::queueDir(root), item);
        QPointer<IpcConnection> c(conn);
        const QString error = queueSendBackItem(root, item, QStringLiteral("lead"), text, [this, c, root, id, text, round](const QString& e) {
            const auto x = queue::loadItem(queue::queueDir(root), id);
            if (e.isEmpty()) {
                if (x) queueLeadReviewed(root, *x, round, QStringLiteral("lead_sent_back"), text);
                queueChanged(root);
                if (c && !c->closed())
                    c->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("state"), QStringLiteral("running")}}));
                return;
            }
            if (x && x->state == queue::State::Review) {
                queue::Item fresh = *x;
                queueLeadFallback(root, fresh, QStringLiteral("The lead sent it back, but its worker couldn't be resumed: %1").arg(e),
                                  QStringLiteral("fallback"), QStringLiteral("Cortland"));
            }
            if (c && !c->closed()) c->reply(qFail(e));
        });
        if (error.isEmpty()) return;
        if (auto x = queue::loadItem(queue::queueDir(root), id); x && x->state == queue::State::Review)
            queueLeadFallback(root, *x, QStringLiteral("The lead sent it back, but it couldn't go to its worker: %1").arg(error),
                              QStringLiteral("fallback"), QStringLiteral("Cortland"));
        return conn->reply(qFail(error));
    }
    // Accepting: only where you let an agent sign off, and as far as it could.
    const QString refused = QStringLiteral("Accepting %1 is the person's: escalate it.").arg(id);
    auto mayAccept = [this, root](const queue::Item& x) {
        return queue::reviewModeOf(x, m_config ? m_config->queueReview() : QString()) == queue::ReviewMode::Accept &&
               queue::privilegedTrusted(queue::TrustStore(), root, x);
    };
    if (!mayAccept(item)) return conn->reply(qFail(refused));
    QPointer<IpcConnection> c(conn);
    inBackground(
        this,
        [root, branch = item.branch]() -> QString {
            return branch.isEmpty() ? QString() : branchCommit(root, QStringLiteral("refs/heads/") + branch);
        },
        [this, c, root, id, text, round, refused, mayAccept, asked = item.leadAsked](const QString& commit) {
            auto fail = [c](const QString& e) {
                if (c && !c->closed()) c->reply(qFail(e));
            };
            auto x = queue::loadItem(queue::queueDir(root), id);
            if (!x || !queue::leadHas(*x) || x->state != queue::State::Review || x->leadAsked != asked)
                return fail(QStringLiteral("%1's verdict isn't yours to decide any more (the person acted first)").arg(id));
            if (m_queues[root].updating.contains(id))
                return fail(QStringLiteral("%1 is being updated onto its base: try again once that's done").arg(id));
            if (!mayAccept(*x)) return fail(refused);
            // An agent accepts only the commit that was reviewed, and never
            // weakened tests the spec doesn't allow (docs/queue.md, "Weakened tests").
            if (commit != x->reviewHead)
                return fail(QStringLiteral("%1's branch isn't at the commit that was reviewed any more. %2").arg(id, refused));
            if (!queue::allowsWeakenedTests(*x))
                if (const QString held = queue::weakenedHold(*x, commit); !held.isEmpty())
                    return fail(QStringLiteral("%1 %2").arg(refused, held));
            if (const QString e = queueAcceptItem(root, *x, QStringLiteral("lead"), text, commit); !e.isEmpty()) return fail(e);
            queueLeadReviewed(root, *x, round, QStringLiteral("lead_accepted"), text);
            queueChanged(root);
            QJsonObject out{{QStringLiteral("id"), id}, {QStringLiteral("state"), queue::stateName(x->state)},
                            {QStringLiteral("branch"), x->branch}};
            if (!commit.isEmpty()) out[QStringLiteral("accepted_commit")] = commit;
            if (c && !c->closed()) c->reply(qOk(out));
        });
}

void DaemonServer::queueLeadReply(IpcConnection* conn, const QString& action, const QJsonObject& r,
                                  const QString& callerPane) {
    const bool answer = action == QLatin1String("queue_answer");
    // A verdict's (with its key): the feedback, or why it's done.
    const bool sendBack = action == QLatin1String("queue_send_back"), accept = action == QLatin1String("queue_accept");
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    if (!queue::isItemId(id))
        return conn->reply(qFail(QStringLiteral("queue %1 needs an item id (q…)")
                                     .arg(answer ? "answer" : sendBack ? "send-back" : accept ? "accept" : "escalate")));
    if (text.isEmpty())
        return conn->reply(qFail(sendBack ? QStringLiteral("send-back needs your feedback")
                                 : accept ? QStringLiteral("queue accept --for needs why it's done")
                                 : answer ? QStringLiteral("queue answer needs the answer for the worker")
                                        : QStringLiteral("queue escalate needs why it's the person's to decide")));
    // With an escalation: the reply the lead proposes the person sends.
    const QString reply = r.value(QStringLiteral("reply")).toString().trimmed();
    const QString key = r.value(QStringLiteral("for")).toString().trimmed().toLower();
    if (answer && !reply.isEmpty())
        return conn->reply(qFail(QStringLiteral("queue answer takes no reply: the answer itself goes to the worker")));
    if (text.size() > 20000 || reply.size() > 20000)
        return conn->reply(qFail(QStringLiteral("Keep it under 20000 characters")));
    // The item, in whichever queue it's in, led by the caller's pane: a
    // queue this cortlandd has loaded, one an open queue task names, else
    // the caller's own repository (right after a restart, nothing may have
    // loaded it yet).
    auto ledHere = [id, callerPane](const QString& root) -> std::optional<queue::Item> {
        if (root.isEmpty() || callerPane.isEmpty()) return std::nullopt;
        auto it = queue::loadItem(queue::queueDir(root), id);
        if (it && queue::leadOf(*it).compare(callerPane, Qt::CaseInsensitive) == 0) return it;
        return std::nullopt;
    };
    QStringList roots = m_queues.keys();
    for (const taskboard::Task& t : std::as_const(m_tasks))
        if (const QString root = queueRootOf(t.leadPane); !t.done && !root.isEmpty() && !roots.contains(root)) roots << root;
    for (const QString& root : roots)
        if (auto item = ledHere(root)) return queueLeadReplyIn(conn, action, id, text, reply, key, root, *item);
    const DaemonSession* caller = callerPane.isEmpty() ? nullptr : findSessionByPaneId(callerPane);
    // A sandboxed pane's queue is its workspace's, as for every queue action.
    const QString cwd = !caller || caller->exited ? QString()
                        : conn->restricted()      ? caller->sandboxRoot()
                                                  : caller->currentCwd();
    auto refuse = [id, verdict = sendBack || accept](IpcConnection* c) {
        if (verdict)
            return c->reply(qFail(QStringLiteral("Only %1's lead decides a verdict it was sent (--for), from its own pane "
                                                 "(the planning agent's pane that added it)")
                                      .arg(id)));
        c->reply(qFail(QStringLiteral("Only %1's lead answers or escalates its questions, from its own pane "
                                      "(the planning agent's pane that added it)")
                           .arg(id)));
    };
    if (!cwd.startsWith(QLatin1Char('/'))) return refuse(conn);
    QPointer<IpcConnection> c(conn);
    inBackground(this, [cwd] { return mainRoot(cwd); }, [this, c, action, id, text, reply, key, refuse, ledHere](const QString& root) {
        if (!c || c->closed()) return;
        if (auto item = ledHere(root)) return queueLeadReplyIn(c, action, id, text, reply, key, root, *item);
        refuse(c);
    });
}

void DaemonServer::queueLeadReplyIn(IpcConnection* conn, const QString& action, const QString& id, const QString& text,
                                    const QString& reply, const QString& key, const QString& root,
                                    queue::Item found) {
    const bool answer = action == QLatin1String("queue_answer");
    // Its queue, loaded if it wasn't: watched, timed, and recovered.
    if (!m_queues.contains(root)) queueWatch(root);
    if (action == QLatin1String("queue_send_back") || action == QLatin1String("queue_accept") ||
        (!answer && found.state == queue::State::Review && !found.verdict.isEmpty()))
        return queueLeadDecide(conn, action, id, text, reply, key, root, std::move(found));
    std::optional<queue::Item> item = std::move(found);
    if (item->state != queue::State::Blocked || queue::blockedKind(*item) != QLatin1String("question"))
        return conn->reply(qFail(QStringLiteral("%1 isn't waiting on a question (it's %2)").arg(id, queue::stateName(item->state))));
    if (item->leadAsked.isEmpty())
        return conn->reply(qFail(QStringLiteral("%1's question is the person's now (%2)")
                                     .arg(id, item->leadNote.isEmpty() ? QStringLiteral("it went to them") : item->leadNote)));
    // A reply to an earlier question, come late: never taken as this one's.
    if (const QString open = queue::questionKey(queueOpenQuestion(*item).second);
        !key.isEmpty() && !open.isEmpty() && key != open)
        return conn->reply(qFail(QStringLiteral("%1's worker has asked another question since: reply to that one, with "
                                                "the command its message gives").arg(id)));
    const QString qdir = queue::queueDir(root);
    const QString question = m_tasks.contains(item->task) ? [&] {
        const auto& log = m_tasks[item->task].log;
        for (auto e = log.crbegin(); e != log.crend(); ++e)
            if (e->kind == QLatin1String("question")) return e->text;
        return item->reason;
    }() : item->reason;
    if (!answer) {
        queueLeadFallback(root, *item, QStringLiteral("The lead escalated: %1").arg(queue::shortReason(text, queue::kLeadNoteMax)),
                          QStringLiteral("escalate"), QStringLiteral("lead"), text, reply);
        return conn->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("escalated"), true},
                                {QStringLiteral("note"),
                                 reply.isEmpty() ? QStringLiteral("It's the person's now, with your note")
                                                 : QStringLiteral("It's the person's now, with your note and the reply you "
                                                                  "propose: they edit it and send it. The worker doesn't "
                                                                  "get it from you.")}}));
    }
    const QString pane = queueWorkerPane(*item);
    if (pane.isEmpty())
        return conn->reply(qFail(QStringLiteral("%1's worker isn't running any more").arg(id)));
    taskboard::Task& t = m_tasks[item->task];
    const taskboard::Worker* w = t.worker(item->workerId);
    // As the person's answer box sends it: to the worker's input, logged, and
    // the item running again.
    deliverMail(pane, agentmail::wrap(QStringLiteral("lead"), text,
                                      {{QStringLiteral("task"), t.id}, {QStringLiteral("kind"), QStringLiteral("answer")}}),
                {root, id, QStringLiteral("answer"), {}});
    const QString waits = lastMailWaits(pane);
    logToTask(t, QStringLiteral("lead"), w ? taskboard::label(*w) : QStringLiteral("worker"), QStringLiteral("answer"), text);
    appendAnswer(qdir, id,
                 {{QStringLiteral("by"), QStringLiteral("lead")}, {QStringLiteral("kind"), QStringLiteral("answer")},
                  {QStringLiteral("text"), text}, {QStringLiteral("question"), question},
                  {QStringLiteral("question_at"), queueOpenQuestion(*item).second}});
    queueMessaged(pane);
    queueChanged(root);
    QJsonObject result{{QStringLiteral("id"), id}, {QStringLiteral("answered"), true}};
    if (!waits.isEmpty()) {
        result[QStringLiteral("held")] = true;
        result[QStringLiteral("why")] = waits;
    }
    conn->reply(qOk(result));
}

// --- Ask an agent (docs/queue.md, "Ask an agent") ------------------------------------

QPair<QString, QString> DaemonServer::queueOpenQuestion(const queue::Item& item, const QString& qdir) const {
    if (item.task.isEmpty()) return {};
    auto task = m_tasks.constFind(item.task);
    std::optional<taskboard::Task> onDisk;
    if (task == m_tasks.cend()) {
        // After a restart nothing may have loaded it yet: read, not loaded.
        if (qdir.isEmpty()) return {};
        const QString root = QDir::cleanPath(qdir + QStringLiteral("/../.."));
        onDisk = taskboard::parse(readText(QDir(taskboard::tasksDir(root, root)).filePath(item.task + QStringLiteral(".md"))));
        if (!onDisk || onDisk->id != item.task) return {};
    }
    const auto& log = onDisk ? onDisk->log : task->log;
    for (auto e = log.crbegin(); e != log.crend(); ++e)
        if (e->kind == QLatin1String("question"))
            return {e->text, e->at.toUTC().toString(Qt::ISODateWithMs)};
    return {};
}

QJsonObject DaemonServer::queueLeadAdvice(const QString& qdir, const queue::Item& item) const {
    if (item.state == queue::State::Review)
        return item.verdict.isEmpty() || !item.leadAsked.isEmpty() ? QJsonObject()
                                                                   : queue::leadVerdictAdvice(readReviews(qdir, item.id));
    if (item.state != queue::State::Blocked || queue::blockedKind(item) != QLatin1String("question") ||
        !item.leadAsked.isEmpty())
        return {};
    return queue::leadAdvice(readAnswers(qdir, item.id), queueOpenQuestion(item, qdir).second);
}

QJsonObject DaemonServer::queueCurrentDraft(const QString& qdir, const queue::Item& item) const {
    // Only while the item waits on the question it's for, and that question
    // is yours (the lead isn't answering it).
    if (item.state != queue::State::Blocked || queue::blockedKind(item) != QLatin1String("question") ||
        !item.leadAsked.isEmpty())
        return {};
    const QJsonObject d = readDraft(qdir, item.id);
    if (d.isEmpty() || d.value(QStringLiteral("task")).toString() != item.task) return {};
    const QString at = queueOpenQuestion(item, qdir).second;
    if (at.isEmpty() || d.value(QStringLiteral("question_at")).toString() != at) return {};
    return d;
}

QJsonObject DaemonServer::queueDraftJson(const QString& qdir, const queue::Item& item) const {
    const QJsonObject d = queueCurrentDraft(qdir, item);
    if (d.isEmpty()) return {};
    QJsonObject out{{QStringLiteral("by"), d.value(QStringLiteral("by")).toString()},
                    {QStringLiteral("asked_at"), d.value(QStringLiteral("asked_at")).toString()}};
    if (d.contains(QStringLiteral("earlier"))) out[QStringLiteral("earlier")] = d.value(QStringLiteral("earlier"));
    if (draftIsIn(d)) {
        out[QStringLiteral("state")] = QStringLiteral("in");
        for (const char* k : {"text", "why", "yours", "at"})
            if (d.contains(QLatin1String(k))) out[QLatin1String(k)] = d.value(QLatin1String(k));
        return out;
    }
    const QString pane = d.value(QStringLiteral("pane")).toString();
    const DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane);
    // Still opening, or its pane open: asking. Its pane closed with no draft: gone.
    out[QStringLiteral("state")] = pane.isEmpty() || (s && !s->exited) ? QStringLiteral("asking") : QStringLiteral("gone");
    return out;
}

void DaemonServer::queueDrafterGone(const QString& paneId) {
    if (paneId.isEmpty()) return;
    const QString suffix = QStringLiteral(".draft.json");
    for (const QString& root : m_queues.keys()) {
        const QString qdir = queue::queueDir(root);
        const QDir reports(QDir(qdir).filePath(QStringLiteral("reports")));
        for (const QString& f : reports.entryList({QLatin1Char('*') + suffix}, QDir::Files)) {
            const QJsonObject d = readDraft(qdir, f.chopped(suffix.size()));
            if (draftIsIn(d) || d.value(QStringLiteral("pane")).toString() != paneId) continue;
            queueChanged(root);
            break;
        }
    }
}

void DaemonServer::queueEndDraft(const QString& qdir, const queue::Item& item) {
    const QJsonObject d = readDraft(qdir, item.id);
    if (d.isEmpty()) return;
    QFile::remove(draftPath(qdir, item.id));
    QDir(draftDir(qdir, item.id)).removeRecursively();
    if (!d.value(QStringLiteral("opened")).toBool()) return;
    const QString pane = d.value(QStringLiteral("pane")).toString();
    const QString task = d.value(QStringLiteral("task")).toString();
    if (m_tasks.contains(task))
        if (taskboard::Worker* w = m_tasks[task].worker(d.value(QStringLiteral("worker")).toString());
            w && w->status != QLatin1String("done")) {
            w->status = QStringLiteral("done");
            saveTask(m_tasks[task]);
        }
    if (const DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane); s && !s->exited) queueClosePane(pane);
}

void DaemonServer::queueAskAgent(IpcConnection* conn, const QString& root, queue::Item item, bool another) {
    const QString qdir = queue::queueDir(root);
    const QString id = item.id;
    if (item.state != queue::State::Blocked || queue::blockedKind(item) != QLatin1String("question"))
        return conn->reply(qFail(QStringLiteral("%1 isn't waiting on a question (it's %2)").arg(id, queue::stateName(item.state))));
    if (!item.leadAsked.isEmpty())
        return conn->reply(qFail(QStringLiteral("The lead has %1's question: it answers it, or hands it to you").arg(id)));
    const QString workerPane = queueWorkerPane(item);
    if (workerPane.isEmpty())
        return conn->reply(qFail(QStringLiteral("%1's worker isn't running any more: retry it instead").arg(id)));
    const auto [question, questionAt] = queueOpenQuestion(item);
    if (question.trimmed().isEmpty() || questionAt.isEmpty())
        return conn->reply(qFail(QStringLiteral("%1's question isn't in its task file").arg(id)));
    if (const QJsonObject cur = queueDraftJson(qdir, item); cur.value(QStringLiteral("state")).toString() == QLatin1String("asking"))
        return conn->reply(qFail(QStringLiteral("Already asked %1: its draft comes into the answer box")
                                     .arg(cur.value(QStringLiteral("by")).toString() == QLatin1String("lead")
                                              ? QStringLiteral("the lead")
                                              : cur.value(QStringLiteral("by")).toString())));
    // An earlier request: its pane closes. A draft of this question that was
    // in stays offered (earlier), and comes back if this ask fails.
    const QJsonObject previous = queueCurrentDraft(qdir, item);
    queueEndDraft(qdir, item);
    auto putBack = [qdir, id, previous] {
        QDir(draftDir(qdir, id)).removeRecursively();
        if (draftIsIn(previous) || previous.contains(QStringLiteral("earlier"))) writeDraft(qdir, id, previous);
        else QFile::remove(draftPath(qdir, id));
    };
    QJsonArray earlier = previous.value(QStringLiteral("earlier")).toArray();
    if (draftIsIn(previous)) {
        QJsonObject e;
        for (const char* k : {"by", "text", "why", "yours", "at"})
            if (previous.contains(QLatin1String(k))) e[QLatin1String(k)] = previous.value(QLatin1String(k));
        earlier << e;
    }

    queue::DraftContext ctx;
    ctx.answers = readAnswers(qdir, id);
    ctx.question = question;
    ctx.why = item.leadNote;
    QJsonObject record{{QStringLiteral("task"), item.task}, {QStringLiteral("question_at"), questionAt},
                       {QStringLiteral("asked_at"), now(true)}};
    if (!earlier.isEmpty()) record[QStringLiteral("earlier")] = earlier;
    taskboard::Task& t = m_tasks[item.task];

    // The stack's lead, when its pane (or the one its conversation moved to,
    // as for a question) is live and runs an agent. A second opinion
    // (`another`) is never the lead's: it has said what it thinks.
    if (const QString lead = another ? QString() : queue::leadOf(item); !lead.isEmpty()) {
        const DaemonSession* s = findSessionByPaneId(lead);
        queue::LeadPane lp;
        lp.live = s && !s->exited && lead != workerPane;
        lp.agent = lp.live && s->runsAgent();
        if (!lp.live) lp.sameConversation = queueSameConversation(item, workerPane);
        const queue::LeadRoute route = queue::routeQuestion(item, lp);
        if (route.toLead) {
            if (!route.movedTo.isEmpty()) queueMoveLead(root, item, route.movedTo, question);
            const QString pane = queue::leadOf(item);
            record[QStringLiteral("pane")] = pane;
            record[QStringLiteral("by")] = QStringLiteral("lead");
            record[QStringLiteral("opened")] = false;
            writeDraft(qdir, id, record);
            deliverMail(pane, agentmail::wrap(QStringLiteral("the person"), queue::draftAskLead(item, ctx),
                                              {{QStringLiteral("task"), t.id},
                                               {QStringLiteral("queue"), id},
                                               {QStringLiteral("kind"), QStringLiteral("draft")}}));
            logToTask(t, QStringLiteral("you"), QStringLiteral("lead"), QStringLiteral("note"),
                      QStringLiteral("Asked the stack's lead (pane %1) to draft the answer to the worker's question.")
                          .arg(shortIdOf(pane)));
            queueChanged(root);
            return conn->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("asked"), QStringLiteral("lead")},
                                    {QStringLiteral("pane"), pane}}));
        }
    }

    // Else a new agent pane: [queue]'s worker, sandboxed, in the item's
    // worktree, with the brief in a file it can read.
    auto failed = [conn, putBack](const QString& why) {
        putBack();
        conn->reply(qFail(why));
    };
    if (!m_config) return failed(QStringLiteral("No configuration"));
    QStringList argv = QProcess::splitCommand(m_config->queueWorker().trimmed());
    if (argv.isEmpty()) return failed(QStringLiteral("No worker command to ask ([queue] worker)"));
    // It always runs sandboxed.
    if (const QString why = queue::sandboxAgentError(true, {argv}, true); !why.isEmpty()) return failed(why);
    if (!item.stack.isEmpty())
        if (const auto st = queue::loadStack(qdir, item.stack)) {
            ctx.stackTitle = st->title;
            ctx.stackIntro = st->body;
            for (const QString& iid : st->items) {
                if (iid == id) break;
                const auto x = queue::loadItem(qdir, iid);
                if (!x || x->state == queue::State::Dropped) continue;
                ctx.earlier << queue::DraftPhase{x->id, x->title, x->body, readText(queue::reportPath(qdir, x->id))};
            }
        }
    const QString dir = draftDir(qdir, id);
    const QString brief = QDir(dir).filePath(QStringLiteral("brief.md"));
    if (!QDir().mkpath(dir) || QFileInfo(dir).isSymLink() || !writeText(brief, queue::draftBrief(item, ctx)))
        return failed(QStringLiteral("Couldn't write the brief in %1").arg(dir));
    argv << queue::draftPrompt(id, brief);
    const QString by = queue::shortWorker(m_config->queueWorker());
    record[QStringLiteral("pane")] = QString();
    record[QStringLiteral("by")] = by.isEmpty() ? QStringLiteral("agent") : by;
    record[QStringLiteral("opened")] = true;
    writeDraft(qdir, id, record);

    // Below the worker's pane, else beside another queue pane, else a tab.
    QString splitFrom;
    if (const DaemonSession* s = findSessionByPaneId(workerPane); s && !s->exited && !s->paneless && windowForSession(s))
        splitFrom = workerPane;
    const QString tab = queueTabKey(root, item);
    if (splitFrom.isEmpty()) splitFrom = queueTabPane(root, tab);
    QJsonObject spawn{{QStringLiteral("action"), QStringLiteral("task_spawn")},
                      {QStringLiteral("task"), t.id},
                      {QStringLiteral("role"), QStringLiteral("drafter")},
                      {QStringLiteral("text"),
                       QStringLiteral("Draft the person's answer to %1's open question (Ask an agent); its brief is %2.")
                           .arg(id, brief)},
                      {QStringLiteral("command"), QJsonArray::fromStringList(argv)},
                      {QStringLiteral("brief"), false},
                      {QStringLiteral("worktree"), item.branch},
                      {QStringLiteral("worktree_repo"), root},
                      {QStringLiteral("direction"), QStringLiteral("down")},
                      {QStringLiteral("sandbox"), true},
                      {QStringLiteral("sandbox_trust"), true},
                      {QStringLiteral("sandbox_ro"), QJsonArray{dir}}};
    // Opens the item's queue tab when none is there. If another pane is
    // opening it right now, this one opens its own rather than waiting (the
    // person is waiting on the reply); only the first opener marks the tab.
    bool opensTab = false;
    if (splitFrom.isEmpty()) {
        spawn[QStringLiteral("new_tab_title")] = queueTabTitle(root, tab);
        spawn[QStringLiteral("cwd")] = root;
        QueueRunner& run = m_queues[root];
        opensTab = !run.openingTabs.contains(tab);
        if (opensTab) run.openingTabs.insert(tab);
    } else {
        spawn[QStringLiteral("split_from")] = splitFrom;
    }
    const QString askedAt = record.value(QStringLiteral("asked_at")).toString(), taskId = t.id;
    QPointer<IpcConnection> c(conn);
    auto* spawned = new IpcConnection(
        [this, c, root, id, askedAt, taskId, opensTab, tab, by, putBack](const QJsonObject& resp) {
            const QJsonObject pane = resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject();
            const QString paneId = pane.value(QStringLiteral("pane_id")).toString();
            if (opensTab) queueTabOpened(root, tab, paneId);
            const QString qdir = queue::queueDir(root);
            QJsonObject d = readDraft(qdir, id);
            const bool ours = d.value(QStringLiteral("asked_at")).toString() == askedAt;
            if (!resp.value(QStringLiteral("ok")).toBool()) {
                if (ours) {
                    putBack();
                    queueChanged(root);
                }
                if (c && !c->closed())
                    c->reply(qFail(QStringLiteral("Couldn't open an agent's pane: %1").arg(resp.value(QStringLiteral("error")).toString())));
                return;
            }
            if (!ours) {
                // Answered (or asked again) while its pane opened: it closes.
                if (!paneId.isEmpty()) queueClosePane(paneId);
                if (c && !c->closed()) c->reply(qFail(QStringLiteral("%1 doesn't wait on that question any more").arg(id)));
                return;
            }
            d[QStringLiteral("pane")] = paneId;
            d[QStringLiteral("worker")] = pane.value(QStringLiteral("worker")).toString();
            writeDraft(qdir, id, d);
            if (m_tasks.contains(taskId))
                logToTask(m_tasks[taskId], QStringLiteral("you"), pane.value(QStringLiteral("worker")).toString(),
                          QStringLiteral("note"),
                          QStringLiteral("Asked an agent (%1, pane %2) to draft the answer to the worker's question.")
                              .arg(by, shortIdOf(paneId)));
            queueChanged(root);
            if (c && !c->closed())
                c->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("asked"), by}, {QStringLiteral("pane"), paneId}}));
        },
        this);
    queueChanged(root);
    if (!agytrust::isAgyCommand(argv)) {
        handleTask(spawned, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        return;
    }
    // An agy drafter: the item's worktree trusted for agy first, off the event loop.
    QPointer<IpcConnection> sptr(spawned);
    inBackground(
        this, [root, branch = item.branch, wt = item.worktree] { return trustItemWorktree(root, branch, wt); },
        [this, sptr, spawn, root](const QString& log) {
            if (!log.isEmpty()) qInfo("cortlandd: %s", qPrintable(log));
            if (sptr) handleTask(sptr, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        });
}

void DaemonServer::queueDraft(IpcConnection* conn, const QJsonObject& r, const QString& callerPane, bool restricted) {
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    if (!queue::isItemId(id)) return conn->reply(qFail(QStringLiteral("queue draft needs an item id (q…)")));
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    const QString why = r.value(QStringLiteral("why")).toString().trimmed();
    const QString yours = r.value(QStringLiteral("yours")).toString().trimmed();
    if (text.isEmpty() == yours.isEmpty())
        return conn->reply(qFail(QStringLiteral("queue draft needs the answer with --why, or --yours with why it's the "
                                                "person's: one of them")));
    if (!text.isEmpty() && why.isEmpty())
        return conn->reply(qFail(QStringLiteral("queue draft needs --why: one or two lines on what settles it")));
    if (text.size() > 20000 || why.size() > 4000 || yours.size() > 4000)
        return conn->reply(qFail(QStringLiteral("Keep the answer under 20000 characters, and --why or --yours under 4000")));
    // The item whose draft request names the caller's pane: in a queue this
    // cortlandd has loaded, one an open queue task names, else the caller's
    // own repository.
    auto askedHere = [this, id, callerPane](const QString& root) -> std::optional<QPair<queue::Item, QJsonObject>> {
        if (root.isEmpty() || callerPane.isEmpty()) return std::nullopt;
        const QString qdir = queue::queueDir(root);
        const QJsonObject d = readDraft(qdir, id);
        if (d.value(QStringLiteral("pane")).toString().compare(callerPane, Qt::CaseInsensitive) != 0) return std::nullopt;
        auto it = queue::loadItem(qdir, id);
        if (!it) return std::nullopt;
        return QPair<queue::Item, QJsonObject>{*it, d};
    };
    QStringList roots = m_queues.keys();
    for (const taskboard::Task& t : std::as_const(m_tasks))
        if (const QString root = queueRootOf(t.leadPane); !t.done && !root.isEmpty() && !roots.contains(root)) roots << root;
    for (const QString& root : roots)
        if (auto found = askedHere(root)) return queueDraftIn(conn, r, root, found->first, found->second);
    auto refuse = [id](IpcConnection* c) {
        c->reply(qFail(QStringLiteral("Only the pane Cortland asked to draft %1's answer sends its draft").arg(id)));
    };
    const DaemonSession* caller = callerPane.isEmpty() ? nullptr : findSessionByPaneId(callerPane);
    const QString cwd = !caller || caller->exited ? QString() : restricted ? caller->sandboxRoot() : caller->currentCwd();
    if (!cwd.startsWith(QLatin1Char('/'))) return refuse(conn);
    QPointer<IpcConnection> c(conn);
    inBackground(this, [cwd] { return mainRoot(cwd); }, [this, c, r, refuse, askedHere](const QString& root) {
        if (!c || c->closed()) return;
        if (auto found = askedHere(root)) return queueDraftIn(c, r, root, found->first, found->second);
        refuse(c);
    });
}

void DaemonServer::queueDraftIn(IpcConnection* conn, const QJsonObject& r, const QString& root, queue::Item item,
                                QJsonObject record) {
    if (!m_queues.contains(root)) queueWatch(root);
    const QString qdir = queue::queueDir(root);
    const QString id = item.id;
    if (queueCurrentDraft(qdir, item).isEmpty())
        return conn->reply(qFail(QStringLiteral("%1 doesn't wait on the question you were asked about any more (it's %2)")
                                     .arg(id, queue::stateName(item.state))));
    if (draftIsIn(record))
        return conn->reply(qFail(QStringLiteral("Your draft for %1 is in already: the person has it").arg(id)));
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    const QString yours = r.value(QStringLiteral("yours")).toString().trimmed();
    if (!text.isEmpty()) {
        record[QStringLiteral("text")] = text;
        record[QStringLiteral("why")] = r.value(QStringLiteral("why")).toString().trimmed();
    } else {
        record[QStringLiteral("yours")] = yours;
    }
    record[QStringLiteral("at")] = now(true);
    writeDraft(qdir, id, record);
    const QString by = record.value(QStringLiteral("by")).toString();
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], by == QLatin1String("lead") ? QStringLiteral("lead") : by, QStringLiteral("you"),
                  QStringLiteral("note"),
                  text.isEmpty() ? QStringLiteral("Drafted for the person: it's theirs to decide. %1").arg(yours)
                                 : QStringLiteral("Drafted for the person's answer: %1").arg(text));
    queueChanged(root);
    conn->reply(qOk({{QStringLiteral("id"), id},
                     {QStringLiteral("drafted"), true},
                     {QStringLiteral("note"), QStringLiteral("It's in the person's answer box; they edit it and send it. "
                                                             "The worker doesn't get it from you.")}}));
    // A pane Cortland opened for it is done: it closes, after its reply.
    if (record.value(QStringLiteral("opened")).toBool()) {
        const QString pane = record.value(QStringLiteral("pane")).toString();
        const QString task = record.value(QStringLiteral("task")).toString();
        if (m_tasks.contains(task))
            if (taskboard::Worker* w = m_tasks[task].worker(record.value(QStringLiteral("worker")).toString())) {
                w->status = QStringLiteral("done");
                saveTask(m_tasks[task]);
            }
        QTimer::singleShot(300, this, [this, pane] {
            if (const DaemonSession* s = findSessionByPaneId(pane); s && !s->exited) queueClosePane(pane);
        });
    }
}

void DaemonServer::queueDraftSent(const QString& workerPane, const QString& id, const QString& text, const QString& from) {
    const QString root = queueRootOf(m_parentOf.value(workerPane));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(workerPane, &w);
    if (!t || !w || w->role != id) return;
    const QString qdir = queue::queueDir(root);
    const auto item = queue::loadItem(qdir, id);
    if (!item || item->task != t->id) return;
    const QJsonObject d = queueCurrentDraft(qdir, *item);
    // Whose text was in the box: the one named, if it did offer some for this
    // question (the lead's advice, or a draft); else the draft in now.
    QString by;
    if (from.isEmpty()) {
        if (d.contains(QStringLiteral("text"))) by = d.value(QStringLiteral("by")).toString();
    } else if (from == QLatin1String("lead") && !queueLeadAdvice(qdir, *item).isEmpty()) {
        by = from;
    } else {
        QJsonArray offered = d.value(QStringLiteral("earlier")).toArray();
        offered << d;
        for (const QJsonValue& v : std::as_const(offered)) {
            const QJsonObject o = v.toObject();
            if (o.contains(QStringLiteral("text")) && o.value(QStringLiteral("by")).toString() == from) by = from;
        }
    }
    if (by.isEmpty()) return;
    appendAnswer(qdir, id,
                 {{QStringLiteral("by"), QStringLiteral("you")},
                  {QStringLiteral("kind"), QStringLiteral("answer")},
                  {QStringLiteral("text"), text.trimmed()},
                  {QStringLiteral("question"), queueOpenQuestion(*item).first},
                  {QStringLiteral("drafted_by"), by}});
}

}  // namespace cortlandd
