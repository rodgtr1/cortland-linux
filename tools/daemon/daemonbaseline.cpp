// A queue item's failing checks, compared with its pinned base: the commit
// its branch was made from (Item::baseCommit), never where its base branch is
// now. They run again there, in a disposable detached worktree, with the
// same commands, environment and sandbox as the item's own and under the same
// heavy-check permit; only failures that are new there (regressions) go back
// to the worker. docs/queue.md, "The base".

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "ipcserver.h"
#include "queue.h"
#include "taskboard.h"
#include "verify.h"
#include "worktrees.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QTimer>
#include <QUuid>

namespace cortlandd {

using namespace daemonqueue;

namespace {

// What of the base's result is kept with the attempt and for reuse: its
// evidence, and each check without the output of those that passed.
QJsonObject keptBase(const QJsonObject& result) {
    QJsonArray checks;
    for (const QJsonValue& v : result.value(QStringLiteral("checks")).toArray()) {
        QJsonObject c = v.toObject();
        if (c.value(QStringLiteral("state")).toString() == QLatin1String("passed")) c.remove(QStringLiteral("output_tail"));
        else
            c[QStringLiteral("output_tail")] =
                QString::fromUtf8(c.value(QStringLiteral("output_tail")).toString().toUtf8().right(queue::kAttemptOutputBytes));
        checks << c;
    }
    return {{QStringLiteral("status"), result.value(QStringLiteral("status"))},
            {QStringLiteral("passed"), result.value(QStringLiteral("passed"))},
            {QStringLiteral("failed"), result.value(QStringLiteral("failed"))},
            {QStringLiteral("checks"), checks},
            {QStringLiteral("evidence"), result.value(QStringLiteral("evidence"))}};
}

// `dir` is one of the queue's disposable base worktrees (nothing else is
// ever removed from here).
bool isBaselineDir(const QString& qdir, const QString& dir) {
    const QString runs = QDir::cleanPath(queue::baselineRunsDir(qdir));
    const QString d = QDir::cleanPath(dir);
    return d.startsWith(runs + QLatin1Char('/')) && !d.mid(runs.size() + 1).contains(QLatin1Char('/'));
}

}  // namespace

QString daemonqueue::removeDisposable(const QString& root, const QString& dir) {
    QString note;
    if (QFileInfo(dir).exists()) {
        const Git g = git(root, {QStringLiteral("worktree"), QStringLiteral("remove"), QStringLiteral("--force"), dir});
        if (!g.ok) note = g.err.trimmed();
        // Not git's (setup failed half-way), or it wouldn't: the folder goes anyway.
        if (QFileInfo(dir).exists() && !QDir(dir).removeRecursively()) note = QStringLiteral("couldn't remove %1").arg(dir);
    }
    git(root, {QStringLiteral("worktree"), QStringLiteral("prune")});
    return note;
}

bool DaemonServer::queueCompareWithBase(const QString& root, const QString& id, quint64 generation,
                                        const QString& reported, const QJsonObject& resp, qint64 waitedMs) {
    if (!resp.value(QStringLiteral("ok")).toBool()) return false;
    const QJsonObject res = resp.value(QStringLiteral("result")).toObject();
    const QJsonObject evidence = res.value(QStringLiteral("evidence")).toObject();
    if (evidence.value(QStringLiteral("inputs_changed")).toBool()) return false;  // stale: nothing to compare
    const QJsonArray checks = res.value(QStringLiteral("checks")).toArray();
    const int through = queue::baselineThrough(checks);
    if (through == 0) return false;  // passed, or nothing the base could explain
    const QString qdir = queue::queueDir(root);
    const auto item = queue::loadItem(qdir, id);
    if (!item || item->state != queue::State::Checking || item->reported != reported) return false;
    const QString baseCommit = item->baseCommit;
    auto settle = [this, root, id, generation, reported, resp, waitedMs](const queue::BaseComparison& c) {
        queueSettleChecks(root, id, generation, reported, resp, waitedMs, &c);
    };
    auto unknown = [&](const QString& why) {
        settle(queue::compareWithBase(checks, {}, baseCommit, why));
        return true;
    };
    // Dirty inputs, or no pinned base: nothing to compare with. Never the
    // base branch as it is now.
    if (const QString why = queue::baselineRefusal(*item, evidence); !why.isEmpty()) return unknown(why);
    const taskboard::Worker* w = m_tasks.contains(item->task) ? m_tasks[item->task].worker(item->workerId) : nullptr;
    const QString pane = w ? w->paneId : QString();
    const DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane);
    if (!s || s->exited) return unknown(QStringLiteral("the worker's pane is gone, so the base can't run as its checks did"));

    // The same inputs compared before: that result, never one for others.
    const QString key = queue::baselineKey(baseCommit, evidence.value(QStringLiteral("config")).toString(),
                                           evidence.value(QStringLiteral("environment")).toString(), s->isSandboxed());
    if (const auto kept = queue::loadBaseline(qdir, key, through)) {
        const QString why = queue::baselineIncomparable(
            evidence, {{QStringLiteral("ok"), true}, {QStringLiteral("result"), *kept}}, baseCommit, through);
        queue::BaseComparison c = queue::compareWithBase(checks, *kept, baseCommit, why);
        if (why.isEmpty()) c.state = QStringLiteral("reused");
        c.base = *kept;
        settle(c);
        return true;
    }

    // A worktree of its own, detached at the pinned commit; the item stays
    // checking (and holds its place) while it's made and run.
    const QString dir = QDir(queue::baselineRunsDir(qdir))
                            .filePath(id + QLatin1Char('-') + QUuid::createUuid().toString(QUuid::Id128).left(12));
    m_queues[root].baselines.insert(id, {generation, dir, pane});
    qInfo("queue %s: %s's failures are compared with its base %s in %s", qPrintable(root), qPrintable(id),
          qPrintable(baseCommit.left(12)), qPrintable(dir));
    inBackground(
        this,
        [root, dir, baseCommit]() -> QString {
            if (!QDir().mkpath(QFileInfo(dir).path())) return QStringLiteral("couldn't make %1").arg(QFileInfo(dir).path());
            const Git c = git(root, {QStringLiteral("cat-file"), QStringLiteral("-e"), baseCommit + QStringLiteral("^{commit}")});
            if (!c.ok) return QStringLiteral("the pinned base commit %1 isn't in the repository").arg(baseCommit.left(12));
            worktree::Checkout checkout;
            checkout.root = root;
            checkout.worktree = dir;
            checkout.commit = baseCommit;
            const auto safe = worktree::safeCheckoutArgs(checkout);
            if (!safe.value) return safe.error;
            const Git g = git(root,
                              *safe.value +
                                  QStringList{QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("--detach"),
                                              QStringLiteral("--quiet"), dir, baseCommit},
                              300000);
            if (!g.ok) return QStringLiteral("git worktree add failed: %1").arg(g.err.trimmed().left(500));
            return {};
        },
        [this, root, id, generation, dir, pane, through, baseCommit, key, evidence, checks, settle](const QString& error) {
            QueueRunner& q = m_queues[root];
            // Cancelled meanwhile (queueBaselineCancel removed it, or will).
            if (q.baselines.value(id).generation != generation || q.baselines.value(id).dir != dir) {
                queueBaselineRemove(root, dir);
                return;
            }
            if (!error.isEmpty()) {
                q.baselines.remove(id);
                queueBaselineRemove(root, dir);
                settle(queue::compareWithBase(checks, {}, baseCommit,
                                              QStringLiteral("the base couldn't be set up: %1").arg(error)));
                return;
            }
            GateCall call;
            call.pane = pane;
            call.item = id;
            call.queueRoot = root;
            call.alive = [this, root, id, generation] {
                const bool wanted = m_queues[root].checkRuns.value(id).generation == generation &&
                                    m_queues[root].baselines.value(id).generation == generation;
                if (!wanted) queueBaselineCancel(root, id);
                return wanted;
            };
            // The item's checks were narrowed: so are the base's (and, like
            // them, with no permit below).
            const QString narrow = evidence.value(QStringLiteral("narrow")).toObject().value(QStringLiteral("check")).toString();
            call.launch = [this, pane, dir, through, narrow](std::function<void(const QJsonObject&)> answer) {
                const DaemonSession* s = findSessionByPaneId(pane);
                if (!s) return answer(qFail(QStringLiteral("the worker's pane is gone")));
                initChecks();
                auto here = [this, pane, dir, through, narrow, answer] {
                    m_verify->runBaseline(pane, dir, through, [answer](const QVariantMap& r) {
                        if (!r.value(QStringLiteral("ok")).toBool()) return answer(qFail(r.value(QStringLiteral("error")).toString()));
                        answer(qOk(verify::baselineJson(r)));
                    }, narrow);
                };
                if (ownsChecks(s)) return here();
                // Where its own checks ran: the window that has its pane.
                DaemonClient* win = windowForSession(s, false);
                if (!win) win = activeWindowClient(false);
                QJsonObject req{{QStringLiteral("action"), QStringLiteral("verify_baseline")},
                                {QStringLiteral("pane_id"), pane},
                                {QStringLiteral("dir"), dir},
                                {QStringLiteral("through"), through}};
                if (!narrow.isEmpty()) {
                    req[QStringLiteral("action")] = QStringLiteral("verify_narrow_baseline");
                    req[QStringLiteral("narrow")] = narrow;
                }
                forwardToWindow(nullptr, req, QString(), [this, pane, dir, answer, here](const QJsonObject& resp) {
                    // That window went first, and they're ours now.
                    if (!resp.value(QStringLiteral("ok")).toBool() && !m_shuttingDown && !m_handedOver &&
                        QFileInfo(dir).isDir() && ownsChecks(findSessionByPaneId(pane)))
                        return here();
                    answer(resp);
                }, win);
            };
            call.done = [this, root, id, generation, dir, through, baseCommit, key, evidence, checks,
                         settle](const QJsonObject& base, qint64) {
                if (m_handedOver) return;  // the new cortlandd compares again, and sweeps this worktree
                QueueRunner& q = m_queues[root];
                if (q.baselines.value(id).generation != generation || q.baselines.value(id).dir != dir) return;
                q.baselines.remove(id);
                queueBaselineRemove(root, dir);
                const QString why = queue::baselineIncomparable(evidence, base, baseCommit, through);
                const QJsonObject result = keptBase(base.value(QStringLiteral("result")).toObject());
                queue::BaseComparison c = queue::compareWithBase(checks, result, baseCommit, why);
                if (base.value(QStringLiteral("ok")).toBool()) c.base = result;
                // Kept for the next comparison with the same inputs, only
                // when it stands for them.
                if (why.isEmpty())
                    if (QString e; !queue::saveBaseline(queue::queueDir(root), key, through, result, &e))
                        qWarning("queue %s: %s's base result couldn't be kept: %s", qPrintable(root), qPrintable(id),
                                 qPrintable(e));
                settle(c);
            };
            if (!narrow.isEmpty()) return gateLaunch(0, call, 0);
            gateEnter(call, dir, id + QStringLiteral(" (base)"), false, [this, root, id](bool granted, const QString& reason) {
                if (granted || reason.isEmpty()) return;
                const auto it = queue::loadItem(queue::queueDir(root), id);
                if (!it || !m_tasks.contains(it->task)) return;
                logToTask(m_tasks[it->task], QStringLiteral("Cortland"), QString(), QStringLiteral("note"),
                          QStringLiteral("%1's checks on its base wait their turn: %2").arg(id, reason));
            });
        });
    return true;
}

void DaemonServer::queueBaselineCancel(const QString& root, const QString& id) {
    QueueRunner& q = m_queues[root];
    const auto found = q.baselines.constFind(id);
    if (found == q.baselines.cend()) return;
    const QueueRunner::Baseline b = *found;
    q.baselines.erase(found);
    // A run going is stopped (its answer is dropped: the generation's gone).
    if (const DaemonSession* s = findSessionByPaneId(b.pane); s && m_verify && ownsChecks(s)) {
        m_verify->stopBaseline(b.dir, QStringLiteral("its item's checks aren't wanted any more"));
    } else if (s) {
        DaemonClient* win = windowForSession(s, false);
        if (!win) win = activeWindowClient(false);
        if (win)
            forwardToWindow(nullptr,
                            {{QStringLiteral("action"), QStringLiteral("verify_baseline_stop")},
                             {QStringLiteral("dir"), b.dir},
                             {QStringLiteral("why"), QStringLiteral("its item's checks aren't wanted any more")}},
                            QString(), [](const QJsonObject&) {}, win);
    }
    // After what it ran has had a moment to go.
    QTimer::singleShot(500, this, [this, root, dir = b.dir] { queueBaselineRemove(root, dir); });
}

void DaemonServer::queueBaselineRemove(const QString& root, const QString& dir) {
    if (!isBaselineDir(queue::queueDir(root), dir)) return;
    inBackground(this, [root, dir] { return removeDisposable(root, dir); }, [root, dir](const QString& note) {
        if (!note.isEmpty())
            qWarning("queue %s: base worktree %s: %s", qPrintable(root), qPrintable(dir), qPrintable(note));
    });
}

void DaemonServer::queueBaselineSweep(const QString& root) {
    const QString runs = queue::baselineRunsDir(queue::queueDir(root));
    // Listed now: worktrees made after this are this cortlandd's.
    const QStringList left = QDir(runs).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QString& name : left) {
        qInfo("queue %s: removing base worktree %s left by an earlier cortlandd", qPrintable(root), qPrintable(name));
        queueBaselineRemove(root, QDir(runs).filePath(name));
    }
    if (left.isEmpty() && QFileInfo(runs).isDir())
        inBackground(this, [root] { return git(root, {QStringLiteral("worktree"), QStringLiteral("prune")}).ok; },
                     [](bool) {});
}

}  // namespace cortlandd
