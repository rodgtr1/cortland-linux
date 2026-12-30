// The queue's requests (docs/queue.md): queue_* actions from cortland-ctl and
// the app, and proposed plans. Split from daemonqueue.cpp; the shared helpers
// are in daemonqueue_p.h.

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
#include "queuecandidate.h"
#include "queueoverlap.h"
#include "queuererun.h"
#include "queueexplain.h"
#include "queueverification.h"
#include "taskboard.h"
#include "verify.h"
#include "worktrees.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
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

namespace daemonqueue {

// git's (or gh's) last line, else `fallback`.
QString lastLine(const QString& err, const QString& fallback) {
    const QString why = err.trimmed().split(QLatin1Char('\n')).last().trimmed();
    return why.isEmpty() ? fallback : why;
}

QString shortSha(const QString& sha) { return sha.isEmpty() ? QStringLiteral("nothing") : sha.left(7); }

QString missingAccepted(const QString& root, const QString& branch, const QString& commit, const QString& of,
                        const QHash<QString, QString>& accepted) {
    for (auto i = accepted.begin(); i != accepted.end(); ++i) {
        if (i.key() == of || i.value() == commit) continue;
        if (!git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), i.value(), commit}).ok)
            return QStringLiteral("Nothing was pushed: %1's accepted commit %2 isn't in %3, so the PR wouldn't hold what "
                                  "was accepted. Retry the phases after %1 so they build on it.")
                .arg(i.key(), shortSha(i.value()), branch);
    }
    return {};
}

// What a PR publishes is the accepted commit (`commit`, of item `of`),
// never the branch as it is later: checked here, in this repository, as
// publishing starts. The commit is there, `branch` still has exactly it (no
// commits added or rewritten under the same name since the accept), and
// every other accepted phase and fix of the card is in it. Empty when it
// holds, else why not and what to do.
QString pinnedHolds(const QString& root, const QString& branch, const QString& commit, const QString& of,
                    const QHash<QString, QString>& accepted, const QString& updated) {
    if (commit.isEmpty())
        return QStringLiteral("Nothing was pushed: Cortland has no record of which commit of %1 was accepted (%2 was "
                              "accepted before accepted commits were kept, or its branch couldn't be read then). Retry "
                              "%2 to run it again and accept that run.")
            .arg(branch, of);
    if (!git(root, {QStringLiteral("cat-file"), QStringLiteral("-e"), commit + QStringLiteral("^{commit}")}).ok)
        return QStringLiteral("Nothing was pushed: %1's accepted commit %2 isn't in this repository any more. Retry %1.")
            .arg(of, shortSha(commit));
    const QString tip = git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                                   QStringLiteral("refs/heads/%1^{commit}").arg(branch)})
                            .out.trimmed();
    if (tip != commit && (updated.isEmpty() || tip != updated)) {
        const bool added = !tip.isEmpty() &&
                           git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), commit, tip}).ok;
        if (added) {
            const QString n = git(root, {QStringLiteral("rev-list"), QStringLiteral("--count"), commit + QStringLiteral("..") + tip})
                                  .out.trimmed();
            return QStringLiteral("Nothing was pushed: %1 has %2 commit(s) that weren't accepted (%3 was accepted at %4; "
                                  "the branch is at %5 now). Publishing would pass them off as accepted: move the branch "
                                  "back (git branch -f %1 %4), or put them in a fix item and accept that.")
                .arg(branch, n.isEmpty() ? QStringLiteral("new") : n, of, shortSha(commit), shortSha(tip));
        }
        return QStringLiteral("Nothing was pushed: %1 isn't the commit %2 was accepted at any more (accepted %3; the "
                              "branch is at %4 now: rewritten since). Move the branch back (git branch -f %1 %3), or "
                              "retry %2.")
            .arg(branch, of, shortSha(commit), shortSha(tip));
    }
    return missingAccepted(root, branch, commit, of, accepted);
}

// Why a stack or loose item (`sid`) held by an open fix, a draft included,
// is neither published, diffed nor dismissed, whatever was shown earlier.
QString heldText(const QString& sid, const queue::StackReady& rd) {
    return QStringLiteral("Nothing was done: %1 isn't ready%2. Fix %3 isn't accepted yet%4; every fix is accepted or "
                          "dropped first")
        .arg(queue::isStackId(sid) ? QStringLiteral("stack ") + sid : sid,
             queue::isStackId(sid) ? QString() : QStringLiteral(" for a PR"), rd.openFixes.join(QStringLiteral(", ")),
             rd.pendingDrafts.isEmpty() ? QString()
                                        : QStringLiteral(" (%1: a draft, Mark ready or drop it)")
                                              .arg(rd.pendingDrafts.join(QStringLiteral(", "))));
}

FixableUnit fixableUnit(const QString& root, const QString& sid, const QString& def) {
    FixableUnit u;
    const QString qdir = queue::queueDir(root);
    const QList<queue::Item> all = queue::loadItems(qdir);
    if (queue::isStackId(sid)) {
        const auto st = queue::loadStack(qdir, sid, &u.error);
        if (!st) return u;
        u.title = st->title;
        u.prUrl = st->prUrl;
        u.prBranch = st->prBranch;
        u.rd = queue::stackReady(*st, all, def);
    } else {
        const auto it = queue::loadItem(qdir, sid, &u.error);
        if (!it) return u;
        u.title = it->title;
        u.prUrl = it->prUrl;
        u.prBranch = it->prBranch;
        u.rd = queue::looseReady(*it, all, def);
    }
    if (u.rd.held) u.error = heldText(sid, u.rd);
    else if (!u.rd.ready) u.error = QStringLiteral("Nothing was done: %1 has no accepted work ready for a PR").arg(sid);
    return u;
}

// The checks of `pr` that ran and failed, the first few with the end of their
// log, for a fix's brief. Only GitHub Actions jobs of the PR's own repository
// have one; a log that can't be had is left out. Those GitHub stopped say
// nothing of the code.
QJsonArray failedChecks(const QString& root, const queue::RemotePr& pr) {
    constexpr int kMaxFailed = 10, kMaxLogs = 3;
    constexpr qsizetype kLogBytes = 256 * 1024;  // read of each; the excerpt is far less
    QJsonArray out;
    int logs = 0;
    QElapsedTimer spent;  // the panel waits for this: no more logs after a while
    spent.start();
    for (const QJsonValue& v : pr.checkList) {
        QJsonObject c = v.toObject();
        if (c.value(QStringLiteral("state")).toString() != QLatin1String("fail") || queue::isStopped(v) || out.size() >= kMaxFailed) continue;
        if (const auto job = actionsJob(v, pr); job && logs < kMaxLogs && spent.elapsed() < 20000) {
            ++logs;
            const QString host = job->host, repo = job->repo, id = job->id;
            Git log = gh(root, {QStringLiteral("run"), QStringLiteral("view"), QStringLiteral("--job"), id, QStringLiteral("--log-failed"),
                                QStringLiteral("-R"), host + QLatin1Char('/') + repo}, 10000, kLogBytes);
            // Refused while the run's other jobs go on: this one's own log.
            if (!log.ok || log.out.trimmed().isEmpty())
                log = gh(root, {QStringLiteral("api"), QStringLiteral("--hostname"), host,
                                QStringLiteral("repos/%1/actions/jobs/%2/logs").arg(repo, id)}, 10000, kLogBytes);
            if (const QString end = log.ok ? queue::failedLogExcerpt(log.out) : QString(); !end.isEmpty()) c[QStringLiteral("log")] = end;
        }
        out << c;
    }
    return out;
}

}  // namespace daemonqueue

namespace {

// What makes a queue_add a fix item's, compared first (queueAddFix).
constexpr const char* kFixKeys[] = {"fix_of", "tests", "distinct", "uncertain", "check"};

QJsonObject failWith(const QString& e) { return {{QStringLiteral("error"), e}}; }

// What the PR's push is allowed to assume about origin, from the caller.
struct Expect {
    bool remote = false;   // expect_remote given (from a preview)
    QString remoteHead;    // what origin's head had then (empty: none)
};

// After a push: origin's `branch`, read back. Its commit when it's `commit`
// (confirmed published), else empty, with a note in `out`.
void confirmPublished(const QString& root, const QString& branch, const QString& commit, QJsonObject& out) {
    QString now, why;
    if (originHead(root, branch, &now, &why) && now == commit) {
        out[QStringLiteral("published")] = commit;
        return;
    }
    out[QStringLiteral("unconfirmed")] = why.isEmpty()
                                             ? QStringLiteral("origin's %1 is at %2 after the push, not %3")
                                                   .arg(branch, shortSha(now), shortSha(commit))
                                             : QStringLiteral("couldn't read %1 back from origin: %2").arg(branch, why);
}

// Asked right before origin or GitHub is changed, off the event loop: the
// queue's files as they are by now, since the checks before it (git and gh)
// take a while. Why `commit` is no longer what `sid` publishes (a fix added
// since, an item retried or dropped); empty when it still is.
QString publishStopped(const QString& qdir, const QString& sid, const QString& def, const QString& commit) {
    const QList<queue::Item> items = queue::loadItems(qdir);
    queue::StackReady rd;
    if (queue::isStackId(sid)) {
        if (const auto st = queue::loadStack(qdir, sid)) rd = queue::stackReady(*st, items, def);
    } else if (const auto it = queue::loadItem(qdir, sid)) {
        rd = queue::looseReady(*it, items, def);
    }
    if (rd.held) return heldText(sid, rd);
    if (!rd.ready) return QStringLiteral("Nothing was done: %1 isn't ready for a PR any more").arg(sid);
    if (rd.commit != commit)
        return QStringLiteral("Nothing was done: the commit %1 publishes changed meanwhile (%2 then, %3 now). Try again.")
            .arg(sid, shortSha(commit), shortSha(rd.commit));
    return {};
}

// Asked before `commit` is published onto origin's `onto`, a preview
// included (docs/queue.md, "Before a PR is pushed"): the refusal when the two
// conflict (`code`: "conflict", with the files and the target's commit) or it
// can't be told; empty when they merge.
QJsonObject conflictRefusal(const QString& root, const QString& commit, const QString& onto, IntegrationCache& cache) {
    const TargetConflicts t = targetConflicts(root, commit, onto, cache);
    if (!t.error.isEmpty()) return failWith(QStringLiteral("Nothing was pushed: %1").arg(t.error));
    if (t.files.isEmpty()) return {};
    QJsonObject out = failWith(QStringLiteral("Nothing was pushed: it conflicts with %1 in %2. Fix with an agent, "
                                              "on its card, opens an agent to resolve it with you.")
                                   .arg(onto, t.files.size() == 1 ? QStringLiteral("1 file")
                                                                  : QStringLiteral("%1 files").arg(t.files.size())));
    out[QStringLiteral("code")] = QStringLiteral("conflict");
    out[QStringLiteral("conflict_files")] = QJsonArray::fromStringList(t.files);
    out[QStringLiteral("target_branch")] = onto;
    out[QStringLiteral("target_commit")] = t.target;
    return out;
}

// "The hooks in .husky were skipped.", when a push from `root` leaves out a
// pre-push hook as an agent can change it (gitguard.h); else empty.
QString skippedByPush(const QString& root) { return gitguard::skippedHooks(root, {QStringLiteral("pre-push")}).said(); }

// Push to PR (docs/queue.md, "Push to PR"): the PR Open PR opened before
// (`url`, on its head branch `head`) gets the card's accepted `commit`, off
// the event loop. The PR is looked up by its head branch in origin's
// repository and must be the same PR, open, from that branch there (not a
// fork's), onto `onto`; origin's head branch must be an ancestor of the
// commit, and still what Cortland last published there (`published`), or
// what the preview showed (`expect`). Then origin's head branch alone is
// fast-forwarded to the commit, leased on what origin had: no other branch
// pushed, no PR created or retargeted. Anything else answers why and leaves
// origin as it was. `preview`: everything checked, nothing pushed. `stopped`:
// asked last, right before the push (publishStopped). `conflicts`: asked
// before anything is to be pushed or previewed (conflictRefusal).
QJsonObject updatePr(const QString& root, const QString& branch, const QString& commit, const QString& onto,
                     const QString& url, const QString& head, const QString& published, const Expect& expect,
                     bool preview, const std::function<QString()>& stopped,
                     const std::function<QJsonObject()>& conflicts, int pushTimeoutMs, IntegrationCache& cache, QJsonObject out) {
    auto fail = failWith;
    const int number = queue::prNumber(url);
    if (head.isEmpty() || number <= 0)
        return fail(QStringLiteral("Can't update the PR: its record (%1) doesn't say which PR and branch it is")
                        .arg(url));
    // The PR, as origin's repository has it for that head branch.
    const Git view = gh(root, {QStringLiteral("pr"), QStringLiteral("view"), head, QStringLiteral("--json"),
                               QStringLiteral("url,number,state,headRefName,baseRefName,isCrossRepository")});
    if (!view.ok)
        return fail(QStringLiteral("Can't update PR #%1: gh couldn't look it up: %2")
                        .arg(number)
                        .arg(queue::ghFailure(view.err.trimmed().isEmpty() ? view.out : view.err)));
    QJsonParseError perr;
    const QJsonObject pr = QJsonDocument::fromJson(view.out.toUtf8(), &perr).object();
    if (perr.error != QJsonParseError::NoError || pr.isEmpty())
        return fail(QStringLiteral("Can't update PR #%1: gh's answer wasn't a pull request").arg(number));
    auto norm = [](QString u) {
        u = u.trimmed();
        while (u.endsWith(QLatin1Char('/'))) u.chop(1);
        return u;
    };
    if (norm(pr.value(QStringLiteral("url")).toString()) != norm(url) || pr.value(QStringLiteral("number")).toInt() != number)
        return fail(QStringLiteral("Can't update PR #%1: %2 on origin belongs to %3, not to it")
                        .arg(number)
                        .arg(head, pr.value(QStringLiteral("url")).toString().isEmpty()
                                       ? QStringLiteral("another pull request")
                                       : pr.value(QStringLiteral("url")).toString()));
    if (pr.value(QStringLiteral("state")).toString() != QLatin1String("OPEN"))
        return fail(QStringLiteral("Can't update PR #%1: it's %2, not open")
                        .arg(number)
                        .arg(pr.value(QStringLiteral("state")).toString().toLower()));
    if (pr.value(QStringLiteral("headRefName")).toString() != head || pr.value(QStringLiteral("isCrossRepository")).toBool())
        return fail(QStringLiteral("Can't update PR #%1: its head is no longer %2 on origin").arg(number).arg(head));
    if (const QString b = pr.value(QStringLiteral("baseRefName")).toString(); b != onto)
        return fail(QStringLiteral("Can't update PR #%1: it goes onto %2 now, not %3").arg(number).arg(b, onto));
    // Origin's head branch as origin has it now.
    QString remote, why;
    if (!originHead(root, head, &remote, &why))
        return fail(why.startsWith(QLatin1String("origin has more"))
                        ? QStringLiteral("Can't update PR #%1: %2").arg(number).arg(why)
                        : QStringLiteral("Couldn't ask origin for %1: %2").arg(head, why));
    if (remote.isEmpty()) return fail(QStringLiteral("Can't update PR #%1: origin has no %2").arg(number).arg(head));
    if (expect.remote && remote != expect.remoteHead)
        return fail(QStringLiteral("Can't update PR #%1: origin's %2 moved since the preview (it had %3, it has %4 now). "
                                   "Nothing was pushed: preview again and check what's there.")
                        .arg(number)
                        .arg(head, shortSha(expect.remoteHead), shortSha(remote)));
    out[QStringLiteral("url")] = url;
    out[QStringLiteral("existing")] = true;
    out[QStringLiteral("pr_branch")] = head;
    out[QStringLiteral("head")] = commit;
    out[QStringLiteral("commit")] = commit;
    out[QStringLiteral("remote_head")] = remote;
    if (remote == commit) {
        out[QStringLiteral("pushed")] = false;  // it has it already
        if (preview) out[QStringLiteral("preview")] = true;
        else out[QStringLiteral("published")] = commit;  // just read from origin
        out[QStringLiteral("plan")] = QStringLiteral("none");
        return out;
    }
    // Only forward: what origin has must be in the accepted commit.
    if (!git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), remote, commit}).ok)
        return fail(QStringLiteral("Can't update PR #%1: %2 on origin has commits %3 doesn't (it was pushed to since)")
                        .arg(number)
                        .arg(head, branch));
    // Pushed to by someone else since Cortland published it: not built on
    // unless the preview showed it and you went ahead. The preview says so.
    // Its base merged in on GitHub isn't someone else's work.
    const bool foreign = !published.isEmpty() && remote != published && !onlyBaseMerges(root, published, remote, onto, cache);
    if (foreign) out[QStringLiteral("published_commit")] = published;
    if (foreign && preview) {
        out[QStringLiteral("foreign_push")] = true;
        out[QStringLiteral("foreign_note")] = QStringLiteral("origin's %1 is at %2, not %3 where Cortland published it: "
                                                             "someone else pushed to it (it's in the accepted commit)")
                                                  .arg(head, shortSha(remote), shortSha(published));
    }
    if (foreign && !preview && !expect.remote)
        return fail(QStringLiteral("Can't update PR #%1: origin's %2 is at %3, not %4 where Cortland published it: "
                                   "someone else pushed to it. Nothing was pushed: preview the update to see what's "
                                   "there, then push with what the preview showed.")
                        .arg(number)
                        .arg(head, shortSha(remote), shortSha(published)));
    if (const QJsonObject no = conflicts(); !no.isEmpty()) return no;
    out[QStringLiteral("plan")] = QStringLiteral("update");
    if (preview) {
        out[QStringLiteral("preview")] = true;
        out[QStringLiteral("pushed")] = false;
        return out;
    }
    if (const QString why = stopped(); !why.isEmpty()) return fail(why);
    // Leased on what origin had as checked: should it move meanwhile, the
    // push is refused (and it's a fast-forward, checked above).
    const QString hooks = skippedByPush(root);
    const Git push = git(root, {QStringLiteral("push"), QStringLiteral("--force-with-lease=refs/heads/%1:%2").arg(head, remote),
                                QStringLiteral("origin"), QStringLiteral("%1:refs/heads/%2").arg(commit, head)},
                         pushTimeoutMs);
    if (!push.ok)
        return fail(QStringLiteral("Couldn't push %1 to %2: %3").arg(branch, head, lastLine(push.err, QStringLiteral("git push failed"))));
    out[QStringLiteral("pushed")] = true;
    if (!hooks.isEmpty()) out[QStringLiteral("hooks_skipped")] = hooks;
    confirmPublished(root, head, commit, out);
    return out;
}

}  // namespace

// --- Requests -----------------------------------------------------------------

void DaemonServer::handleQueue(IpcConnection* conn, const QString& action, const QJsonObject& request,
                               const QString& callerPane, const DaemonSession* callerSession) {
    // The item a fix item's finder works on or reviews (queueAddFix):
    // cortlandd's to say, never the request's.
    QJsonObject r = request;
    r.remove(QStringLiteral("_from_item"));
    if (action == QLatin1String("queue_add") && !callerPane.isEmpty())
        if (const taskboard::Task* t = taskOfWorkerConst(callerPane); t && !t->queueItem.isEmpty()) r[QStringLiteral("_from_item")] = t->queueItem;
    if (!m_config || !m_config->queueEnabled()) {
        conn->reply(qFail(QStringLiteral("The queue is off: turn it on in Preferences > Agents > Work queue "
                                          "([queue] enabled = true in config.toml)")));
        return;
    }
    // Every repository's at once: for the person, or an agent of theirs that
    // may look anywhere. Not a sandboxed pane, which has its own repository's
    // queue only, nor the queue's own workers, reviewers and fixes.
    if (action == QLatin1String("queue_overview")) {
        if (conn->restricted() || (callerSession && callerSession->isSandboxed()))
            return conn->reply(qFail(QStringLiteral("A sandboxed pane can only use its own repository's queue: not every "
                                                    "repository's (cortland-ctl queue list has its own)")));
        const taskboard::Task* t = taskOfWorkerConst(callerPane);
        if ((t && (isQueueLead(t->leadPane) || !t->queueItem.isEmpty())) ||
            (callerSession && queue::startsFix(callerSession->launchArgv())))
            return conn->reply(qFail(QStringLiteral("Not from a queue worker's or reviewer's pane: its item's own queue is "
                                                    "all it may read (cortland-ctl queue list)")));
        return queueOverview(conn);
    }
    // The verdict is the item's reviewer's alone, from its pane.
    r[QStringLiteral("_caller_pane")] = callerPane;  // who lead_pane may be told to
    if (action == QLatin1String("queue_verdict")) return queueVerdict(conn, r, callerPane);
    // An answer or escalation is the item's lead's alone, from its pane.
    if (action == QLatin1String("queue_answer") || action == QLatin1String("queue_escalate"))
        return queueLeadReply(conn, action, r, callerPane);
    // So is its decision on a verdict it was sent, which names the verdict's
    // key; without one these are yours, from no agent's pane (below).
    if ((action == QLatin1String("queue_send_back") || action == QLatin1String("queue_accept")) &&
        r.contains(QStringLiteral("for")))
        return queueLeadReply(conn, action, r, callerPane);
    // A draft of your answer is the asked pane's alone, from that pane.
    if (action == QLatin1String("queue_draft")) return queueDraft(conn, r, callerPane, conn->restricted());
    const bool restricted = conn->restricted();
    // An agent's pane (sandboxed, a task's worker, or running an agent) may
    // add drafts and read, nothing more: a planning agent fills the queue,
    // only you start, accept or send back.
    // So is the pane of a fix's agent, whatever its agent says of itself.
    const bool agent = restricted ||
                       (callerSession && (callerSession->isSandboxed() || callerSession->runsAgent() ||
                                          queue::startsFix(callerSession->launchArgv()))) ||
                       (!callerPane.isEmpty() && taskOfWorkerConst(callerPane));
    if (agent && !queue::agentMay(action)) {
        conn->reply(qFail(QStringLiteral("Not from an agent's pane: there, the queue only adds drafts, proposes "
                                         "plans and reads (add, propose, list, show, status)")));
        return;
    }
    // Which repository (docs/queue.md, "Which queue"): a sandboxed pane's
    // own, whatever it names; otherwise the one it names (--repo), else the
    // request's directory, else the caller's. Any of them may be a worktree:
    // mainRoot() takes it to its main checkout, whose queue every worktree
    // shares.
    const QString repo = r.value(QStringLiteral("repo")).toString();
    QString dir;
    if (restricted) {
        if (!callerSession || callerSession->sandboxRoot().isEmpty()) {
            conn->reply(qFail(QStringLiteral("A sandboxed pane without a workspace has no queue")));
            return;
        }
        dir = callerSession->sandboxRoot();
    } else {
        dir = !repo.isEmpty() ? repo : r.value(QStringLiteral("cwd")).toString();
        if (dir.isEmpty() && callerSession) dir = callerSession->currentCwd();
        // The panel names the focused pane: a queue worker's is its queue's,
        // even once Accept has removed the worktree it sits in.
        if (const taskboard::Task* t = taskOfWorkerConst(r.value(QStringLiteral("pane_id")).toString());
            t && isQueueLead(t->leadPane))
            dir = queueRootOf(t->leadPane);
    }
    if (!restricted && !repo.isEmpty() && (!repo.startsWith(QLatin1Char('/')) || !QFileInfo(repo).isDir())) {
        conn->reply(qFail(QStringLiteral("--repo %1 isn't a folder").arg(repo)));
        return;
    }
    if (!dir.startsWith(QLatin1Char('/')) || !QFileInfo(dir).isDir()) {
        conn->reply(qFail(QStringLiteral("Invalid arguments for command: %1 (cwd: an absolute directory in the "
                                         "repository)")
                              .arg(action)));
        return;
    }
    // The planning agent's pane leads what it adds (docs/queue.md, "The
    // lead"); a queue worker's or reviewer's pane doesn't (its fix items
    // take their owner's lead), and you (no agent) lead nothing.
    QString adder;
    // A proposal records the same pane: it leads what the person adds from it.
    if ((action == QLatin1String("queue_add") || action == QLatin1String("queue_propose")) && !callerPane.isEmpty() &&
        callerSession && callerSession->runsAgent()) {
        const taskboard::Task* t = taskOfWorkerConst(callerPane);
        if (!t || !isQueueLead(t->leadPane)) adder = callerPane;
    }
    // A sandboxed pane: its own repository, found without git and without
    // trusting a pointer the sandbox could have written (queue::sandboxedRoot).
    // Naming another (--repo) is refused, never followed.
    if (restricted) {
        QString why;
        const QString root = queue::sandboxedRoot(dir, &why);
        if (root.isEmpty()) {
            conn->reply(qFail(QStringLiteral("No queue for this sandboxed pane: %1. A sandboxed pane can only use its "
                                             "own repository's queue; tell the person.")
                                  .arg(why)));
            return;
        }
        if (!repo.isEmpty()) {
            const QString named = QFileInfo(repo).canonicalFilePath();
            const QString ws = QFileInfo(dir).canonicalFilePath();
            if (named.isEmpty() || (named != root && named != ws && !named.startsWith(ws + QLatin1Char('/')))) {
                conn->reply(qFail(QStringLiteral("A sandboxed pane can only use its own repository's queue (%1), "
                                                 "not %2")
                                      .arg(root, repo)));
                return;
            }
        }
        return queueAction(conn, action, r, root, agent, adder, restricted);
    }
    QPointer<IpcConnection> c(conn);
    const bool fromPane = !callerPane.isEmpty();
    inBackground(this, [dir] { return mainRoot(dir); },
                 [this, c, action, r, agent, dir, adder, restricted, repo, fromPane](const QString& root) {
        if (!c || c->closed()) return;
        if (root.isEmpty()) {
            if (!repo.isEmpty())
                c->reply(qFail(QStringLiteral("No queue: --repo %1 isn't in a git repository (nor a worktree of one)")
                                   .arg(dir)));
            else if (fromPane)
                c->reply(qFail(QStringLiteral("No queue for this pane: its folder, %1, isn't in a git repository (nor "
                                              "a worktree of one). Ask the person which repository's queue it goes "
                                              "in, then run the command again with --repo <that repository>")
                                   .arg(dir)));
            else
                c->reply(qFail(QStringLiteral("Not in a git repository: %1").arg(dir)));
            return;
        }
        queueAction(c, action, r, root, agent, adder, restricted);
    });
}

QJsonObject DaemonServer::withPublish(const QString& root, QJsonObject integration) const {
    const QString unit = integration.value(QStringLiteral("unit")).toString();
    if (const auto fixes = m_fixes.constFind(root); fixes != m_fixes.cend()) {
        const auto fix = fixes->branches.constFind(
            integration.value(QStringLiteral("accepted")).toObject().value(QStringLiteral("branch")).toString());
        if (fix != fixes->branches.cend() && fix->unit == unit)
            if (const QString pane = queueFixPane(root, unit, fix->item); !pane.isEmpty()) {
                integration[QStringLiteral("fix_pane")] = pane;
                integration[QStringLiteral("fix_agent")] = fixAgentNow(findSessionByPaneId(pane));
            }
    }
    const auto q = m_queues.constFind(root);
    if (q == m_queues.cend()) return integration;
    const auto p = q->publishes.constFind(unit);
    if (p == q->publishes.cend()) return integration;
    if (p->working) integration[QStringLiteral("publishing")] = true;
    // Something else was accepted since: that failure says nothing of it.
    else if (p->commit == integration.value(QStringLiteral("accepted")).toObject().value(QStringLiteral("commit")).toString() ||
             p->commit == integration.value(QStringLiteral("fix")).toObject().value(QStringLiteral("tip")).toString())
        integration[QStringLiteral("publish_error")] = p->error;
    return integration;
}

void DaemonServer::queueAction(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& root,
                               bool agent, const QString& adder, bool restricted) {
    const QString qdir = queue::queueDir(root);
    QueueRunner& run = m_queues[root];
    run.root = root;
    queueWatch(root);
    // What it changes is in the next queue_overview at once, not when the
    // folder settles (what goes on after the reply says queueChanged).
    const auto touch = qScopeGuard([this, &action, &root] {
        if (action == QLatin1String("queue_add") || !queue::agentMay(action)) queueOverviewTouch(root);
    });
    auto reply = [conn](const QJsonObject& o) { conn->reply(o); };
    auto fail = [conn](const QString& e) { conn->reply(qFail(e)); };
    QPointer<IpcConnection> c(conn);

    auto status = [this, root, qdir]() {
        const QueueRunner& q = m_queues[root];
        QJsonObject counts;
        const QList<queue::Item> items = queue::loadItems(qdir);
        for (const queue::Item& it : items) {
            const QString s = queue::stateName(it.state);
            counts[s] = counts.value(s).toInt() + 1;
        }
        // Checking items waiting for their heavy-check permit, or a window, hold no slot.
        const int busy = queue::slotsHeld(items, gateWaitingItems(root));
        QJsonObject o{{QStringLiteral("root"), root},
                      {QStringLiteral("running"), q.on},
                      {QStringLiteral("busy"), busy},
                      {QStringLiteral("max_running"), m_config->queueMaxRunning()},
                      {QStringLiteral("counts"), counts},
                      {QStringLiteral("has_checks"), repoHasChecks(root, m_config)},
                      // Open PR on a Stack ready card needs the GitHub CLI.
                      {QStringLiteral("gh"), !QStandardPaths::findExecutable(QStringLiteral("gh")).isEmpty()},
                      {QStringLiteral("default_worker"), m_config->queueWorker()},
                      {QStringLiteral("review"), queue::reviewModeName(queue::reviewModeOf({}, m_config->queueReview()))},
                      {QStringLiteral("reviewer"), m_config->queueReviewer().trimmed().isEmpty()
                                                       ? queue::defaultReviewer(m_config->queueWorker(), cliInstalled)
                                                       : m_config->queueReviewer().trimmed()}};
        if (!q.why.isEmpty()) o[QStringLiteral("why")] = q.why;
        if (!q.paused.isEmpty()) o[QStringLiteral("paused_why")] = q.paused;
        // The repository's heavy checks: permits, who waits, waits and the peak.
        o[QStringLiteral("heavy_checks")] = gateStatus(root);
        // Open PR, Push to PR and updates onto a base: who has a branch, who waits for it.
        if (const QJsonArray refs = refStatus(root); !refs.isEmpty()) o[QStringLiteral("integrating")] = refs;
        return o;
    };

    if (action == QLatin1String("queue_status")) return reply(qOk(status()));
    if (action == QLatin1String("queue_start")) {
        run.on = true;
        run.why.clear();
        run.paused.clear();
        queueSaveRunner(root);
        queueTick(root);
        queueChanged(root);
        return reply(qOk(status()));
    }
    if (action == QLatin1String("queue_stop")) {
        // Workers already at work go on; nothing new starts.
        run.on = false;
        run.why.clear();
        run.paused.clear();
        queueSaveRunner(root);
        queueChanged(root);
        return reply(qOk(status()));
    }

    if (action == QLatin1String("queue_list") || action == QLatin1String("queue_show")) {
        const QString wantState = r.value(QStringLiteral("state")).toString().trimmed().toLower();
        const QString wantStack = r.value(QStringLiteral("stack")).toString().trimmed().toLower();
        const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
        if (!wantState.isEmpty() && !queue::stateFromName(wantState)) return fail(QStringLiteral("Unknown state ") + wantState);
        const bool show = action == QLatin1String("queue_show");
        if (show && !queue::isItemId(id)) return fail(QStringLiteral("queue show needs an item id (q…)"));
        // The integration view (docs/queue.md, "Integration"): from what's
        // kept of origin's and GitHub's answers; refresh: asked first.
        const bool refresh = r.value(QStringLiteral("refresh")).toBool();
        const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
        // Checking items waiting for their heavy-check permit, and why.
        const QHash<QString, QString> checkWaits = gateWaitReasons(root);
        const QStringList windowWaits = m_queues.value(root).windowWaiting.keys();
        const QSet<QString> reviewWaits = m_queues.value(root).reviewWaiting;
        // Its workers' own checks, waiting or running, and how far those that
        // run are; and the queue's tasks as they are now, for the timelines.
        const ChecksNow checks = checksNow(root);
        QHash<QString, taskboard::Task> tasks;
        for (auto t = m_tasks.cbegin(); t != m_tasks.cend(); ++t)
            if (!t->queueItem.isEmpty()) tasks.insert(t.key(), *t);
        inBackground(
            this,
            [root, qdir, wantState, wantStack, id, show, refresh, cache, checkWaits, windowWaits, reviewWaits, checks,
             tasks, reviewMode = queue::reviewModeName(queue::reviewModeOf({}, m_config->queueReview()))]() -> QJsonObject {
                QStringList errors;
                const QList<queue::Item> items = queue::loadItems(qdir, &errors);
                const QString def = defaultBranch(root);
                // queue_list asks about every item's and card's branch: one
                // git run for them all. queue_show asks git as it goes.
                const std::optional<Refs> refs = show ? std::nullopt : std::optional<Refs>(loadRefs(root));
                auto exists = [&](const QString& b) { return refs ? refs->local(b) : branchExists(root, b); };
                QHash<QString, bool> mergedCache;
                auto isMerged = [&](const QString& b) {
                    if (!mergedCache.contains(b))
                        mergedCache.insert(b, exists(b) && git(root, {QStringLiteral("merge-base"),
                                                                     QStringLiteral("--is-ancestor"), b, def}).ok);
                    return mergedCache.value(b);
                };
                IntegrationLookups next;  // what to look up next, for the reply to start (cortlandd's own key)
                const bool merges = std::any_of(items.cbegin(), items.cend(), queue::waitsForMerge);
                const queue::Tip ask = tipsOf(root);
                const queue::Tip tip = [&](const QString& b) {
                    return refs ? refs->commits.value(QStringLiteral("refs/heads/") + b, b == QLatin1String("HEAD") ? ask(b) : QString())
                                : ask(b);
                };
                const queue::Landed landed = landedCheck(root, items, def, merges ? tip(def) : QString(), *cache, refresh, &next);
                // Every ready item's own wait, and whether it would start now,
                // slots aside: what a paused runner holds back.
                const QHash<QString, QString> held = queue::readyButWaiting(items, isMerged, def, landed, tip);
                auto annotate = [&](QJsonObject& o, const queue::Item& it) {
                    // Whether its worker could be resumed, as far as the item
                    // and its worktree say; whether it's gone, cortlandd adds.
                    if (it.state == queue::State::Review || it.state == queue::State::Blocked)
                        o[QStringLiteral("resume_blocker")] =
                            queue::resumeBlocker(it, !it.worktree.isEmpty() && QFileInfo(it.worktree).isDir());
                    const QString why = it.state == queue::State::Checking
                                            ? checkWaits.value(it.id)
                                            : held.value(it.id);
                    if (!why.isEmpty()) o[QStringLiteral("waiting")] = why;
                    // For its `ask`: the review's whole text, and how many
                    // pictures its worker left.
                    if (it.state == queue::State::Review && !queue::reviewing(it) && it.leadAsked.isEmpty()) {
                        const QJsonArray files = queue::evidence(qdir, it.id);
                        o[QStringLiteral("_pictures")] = int(std::count_if(files.begin(), files.end(), [](const QJsonValue& f) {
                            return f[QStringLiteral("kind")].toString() == QLatin1String("image");
                        }));
                        o[QStringLiteral("_reviews")] = readReviews(qdir, it.id);
                    }
                    if ((it.state == queue::State::Checking && windowWaits.contains(it.id)) ||
                        (queue::reviewing(it) && reviewWaits.contains(it.id)))
                        o[QStringLiteral("waits_for_window")] = true;
                    if (it.state == queue::State::Ready && !held.contains(it.id)) o[QStringLiteral("startable")] = true;
                    // Move to draft, as far as the item says; cortlandd adds
                    // whether the runner is starting it (queueUnreadyError).
                    if (it.state == queue::State::Ready)
                        o[QStringLiteral("_unready_blocker")] = queue::unreadyBlocker(it);
                };
                // Its steps and how long each took (queuetimeline.h).
                auto timelineOf = [&](const queue::Item& it, bool deep) {
                    queue::TimelineLive live;
                    live.waitsForWindow = it.state == queue::State::Checking && windowWaits.contains(it.id);
                    live.waitsForSlot = it.state == queue::State::Checking && checkWaits.contains(it.id) && !live.waitsForWindow;
                    live.reviewWaitsForWindow = queue::reviewing(it) && reviewWaits.contains(it.id);
                    checks.fill(live, it);
                    return queue::timeline(it, queue::timelineRecords(qdir, it, items, tasks, deep), live,
                                           QDateTime::currentMSecsSinceEpoch());
                };
                // Every item's lead, for queueWatchLeads: a finished item's
                // too, as its drawer still shows it.
                QJsonArray leads;
                for (const queue::Item& it : items)
                    if (!queue::leadOf(it).isEmpty())
                        leads << queue::leadJson(it);
                auto withLookups = [&next, &leads](QJsonObject res) {
                    res[QStringLiteral("_leads")] = leads;
                    if (!next.empty())
                        res[QStringLiteral("_lookups")] = QJsonObject{
                            {QStringLiteral("heads"), next.heads}, {QStringLiteral("prs"), QJsonArray::fromStringList(next.prUrls)}};
                    return res;
                };
                if (show) {
                    for (const queue::Item& it : items) {
                        if (it.id != id) continue;
                        QJsonObject o = itemWithGit(root, it, def, true);
                        annotate(o, it);
                        if (const QJsonObject tl = timelineOf(it, true); !tl.isEmpty()) {
                            o[QStringLiteral("timeline")] = tl;
                            if (tl.contains(QStringLiteral("now"))) o[QStringLiteral("step")] = tl.value(QStringLiteral("now"));
                        }
                        if (const QJsonObject lead = queue::leadJson(it); !lead.isEmpty()) o[QStringLiteral("_lead")] = lead;
                        // Why its checks came to what they did (queueexplain.h): the
                        // facts here, the explanation once the pane is known.
                        if (const QJsonObject f = checksFacts(root, qdir, it, def, items, true); !f.isEmpty())
                            o[QStringLiteral("_checks_facts")] = f;
                        // Its updates onto its base branch (queue_update_base).
                        if (const QJsonArray ups = queue::loadBaseUpdates(qdir, it.id); !ups.isEmpty())
                            o[QStringLiteral("base_updates")] = ups;
                        // What else touches its files, as queue_list has it: after
                        // its own view, so a refresh counts. The others' views are
                        // only read for what's merged; nothing is looked up for them.
                        auto addOverlap = [&] {
                            const bool accepted = std::any_of(items.cbegin(), items.cend(), [](const queue::Item& i) {
                                return i.state == queue::State::Done;
                            });
                            const Refs all = loadRefs(root);
                            const QJsonArray views =
                                accepted ? integrationViews(root, items, def, &all, *cache, {}, false, nullptr) : QJsonArray();
                            if (const QJsonObject v = overlapViews(root, items, def, all, views, isMerged, *cache).value(it.id); !v.isEmpty())
                                o[QStringLiteral("overlap")] = v;
                        };
                        // Its stack's (or loose item's) integration view, as queue_list has it.
                        if (const QString unit = queue::unitIdOf(it, items); !unit.isEmpty()) {
                            const QJsonArray views = integrationViews(root, items, def, nullptr, *cache, unit, refresh, &next);
                            if (!views.isEmpty()) o[QStringLiteral("integration")] = views.first();
                        }
                        addOverlap();
                        const QString report = readText(queue::reportPath(qdir, it.id));
                        if (!report.isEmpty()) o[QStringLiteral("report")] = report;
                        if (const QJsonObject c = QJsonDocument::fromJson(it.reportClaims.toUtf8()).object(); !c.isEmpty())
                            o[QStringLiteral("report_claims")] = c;
                        // The last checks, one entry each (name, state, exit_code, output_tail).
                        const QJsonDocument checks = QJsonDocument::fromJson(
                            readText(queue::reportPath(qdir, it.id).chopped(3) + QStringLiteral(".checks.json")).toUtf8());
                        if (checks.isArray()) o[QStringLiteral("checks_results")] = checks.array();
                        // Every run of its checks, oldest first, with what each was for.
                        if (const QList<QJsonObject> attempts = queue::loadAttempts(qdir, it.id); !attempts.isEmpty()) {
                            QJsonArray a;
                            for (const QJsonObject& one : attempts) a << one;
                            o[QStringLiteral("check_attempts")] = a;
                        }
                        // Each agent review's verdict, its whole text.
                        if (const QJsonArray reviews = readReviews(qdir, it.id); !reviews.isEmpty())
                            o[QStringLiteral("reviews")] = reviews;
                        // The lead's answers to its worker, and what became of them.
                        if (const QJsonArray answers = readAnswers(qdir, it.id); !answers.isEmpty())
                            o[QStringLiteral("answers")] = answers;
                        // Send back's feedback that didn't reach a worker, for
                        // the next Send back to fill in.
                        if (it.state == queue::State::Review)
                            if (const QString unsent = readText(unsentFeedbackPath(qdir, it.id)); !unsent.isEmpty())
                                o[QStringLiteral("unsent_feedback")] = unsent;
                        // What the worker saved to show its work.
                        if (const QJsonArray ev = queue::evidence(qdir, it.id); !ev.isEmpty())
                            o[QStringLiteral("evidence")] = ev;
                        return withLookups({{QStringLiteral("item"), o}});
                    }
                    return {{QStringLiteral("error"), QStringLiteral("No queue item %1 in %2").arg(id, root)}};
                }
                QJsonArray out;
                // Past runs: no per-item git (behind, diff) on each refresh.
                const QSet<QString> finished = queue::finishedIds(items);
                for (const queue::Item* it : queue::panelOrder(items)) {
                    if (!wantState.isEmpty() && queue::stateName(it->state) != wantState) continue;
                    if (!wantStack.isEmpty() && it->stack != wantStack) continue;
                    QJsonObject o = itemWithGit(root, *it, def, false, &*refs, !finished.contains(it->id));
                    annotate(o, *it);
                    // Its current step, in its timeline's words.
                    if (!it->task.isEmpty() && it->state != queue::State::Done && it->state != queue::State::Dropped)
                        if (const QJsonObject now = timelineOf(*it, false).value(QStringLiteral("now")).toObject(); !now.isEmpty())
                            o[QStringLiteral("step")] = now;
                    if (!finished.contains(it->id))
                        if (const QJsonObject f = checksFacts(root, qdir, *it, def, items, true); !f.isEmpty())
                            o[QStringLiteral("_checks_facts")] = f;
                    out << o;
                }
                QJsonObject res{{QStringLiteral("root"), root}, {QStringLiteral("default_branch"), def},
                                {QStringLiteral("items"), out}};
                // A ready stack's (or loose item's) card: what stackReadyJson
                // says, with what git and the evidence folders know.
                auto readyJson = [&](const queue::StackReady& rd) {
                    QJsonObject ro = queue::stackReadyJson(rd, items, reviewMode);
                    const bool exists = refs->local(rd.branch);
                    ro[QStringLiteral("exists")] = exists;
                    ro[QStringLiteral("merged")] = exists && isMerged(rd.branch);
                    ro[QStringLiteral("pushed")] = exists && refs->onOrigin(rd.branch);
                    if (const int n = exists ? behindExisting(root, rd.branch, def) : -1; n >= 0) {
                        ro[QStringLiteral("behind")] = n;
                        ro[QStringLiteral("behind_text")] = QStringLiteral("behind %1 by %2").arg(def).arg(n);
                    }
                    if (exists && !rd.base.isEmpty())
                        if (const QString d = shortDiff(root, rd.base, rd.branch); !d.isEmpty()) ro[QStringLiteral("diff")] = d;
                    // Where Open PR aims: the base if origin has it, else
                    // what it waits for; onto the default branch once the
                    // base has merged there (queue::prOnto).
                    const queue::BaseOwner owner = queue::baseOwner(
                        rd.base, items, [&](const QString& s) { return queue::loadStack(qdir, s); });
                    const queue::PrOnto onto =
                        queue::prOnto(rd.base, def, owner, baseFacts(root, rd.branch, rd.base, def, owner, &*refs));
                    if (!onto.onto.isEmpty()) ro[QStringLiteral("pr_base")] = onto.onto;
                    if (!onto.waits.isEmpty()) ro[QStringLiteral("pr_waits")] = onto.waits;
                    if (!onto.note.isEmpty()) ro[QStringLiteral("pr_note")] = onto.note;
                    if (onto.rebase) ro[QStringLiteral("pr_rebase")] = true;
                    QJsonArray phases;
                    int evidence = 0;
                    for (const QJsonValue& p : ro.value(QStringLiteral("phases")).toArray()) {
                        QJsonObject po = p.toObject();
                        const int n = int(queue::evidence(qdir, po.value(QStringLiteral("id")).toString()).size());
                        po[QStringLiteral("evidence")] = n;
                        evidence += n;
                        phases << po;
                    }
                    ro[QStringLiteral("phases")] = phases;
                    ro[QStringLiteral("evidence")] = evidence;
                    return ro;
                };
                // The stacks those items belong to, for their titles and order.
                QJsonArray stacks;
                QSet<QString> seen;
                for (const QJsonValue& v : out) {
                    const QString sid = v.toObject().value(QStringLiteral("stack")).toString();
                    if (sid.isEmpty() || seen.contains(sid)) continue;
                    seen.insert(sid);
                    const auto st = queue::loadStack(qdir, sid);
                    if (!st) continue;
                    QJsonObject so{{QStringLiteral("id"), st->id}, {QStringLiteral("title"), st->title},
                                   {QStringLiteral("items"), QJsonArray::fromStringList(st->items)}};
                    if (!st->prUrl.isEmpty()) so[QStringLiteral("pr_url")] = st->prUrl;
                    if (const queue::Item* it = queue::firstUnfinished(*st, items))
                        if (const QJsonObject lead = queue::leadJson(*it); !lead.isEmpty()) so[QStringLiteral("_lead")] = lead;
                    // Every phase accepted: the stack's review, with what git
                    // and the evidence folders know.
                    // Every phase accepted but a fix still open (a draft
                    // included): held, never ready. What it has so far, its
                    // PR and evidence, to show; nothing to publish from.
                    if (const queue::StackReady rd = queue::stackReady(*st, items, def); rd.ready)
                        so[QStringLiteral("ready")] = readyJson(rd);
                    else if (rd.held)
                        so[QStringLiteral("held")] = readyJson(rd);
                    stacks << so;
                }
                // Each loose item accepted and not merged: a stack of one for
                // its own Ready for PR card (loose: true; its id the item's),
                // or `held` while a fix of it is open, as a stack is: shown
                // even if you'd dismissed it, as that was before the fix.
                // Branches checked only for those not dismissed.
                if (wantState.isEmpty() && wantStack.isEmpty())
                    for (const queue::Item& it : items) {
                        const queue::StackReady rd = queue::looseReady(it, items, def);
                        if (!(rd.held || (rd.ready && !rd.dismissed)) || !refs->local(rd.branch) || isMerged(rd.branch)) continue;
                        QJsonObject ro = readyJson(rd);
                        // One item: its title, not "1 · title".
                        QJsonArray phases = ro.value(QStringLiteral("phases")).toArray();
                        if (!phases.isEmpty()) {
                            QJsonObject p0 = phases[0].toObject();
                            p0[QStringLiteral("label")] = it.title;
                            phases[0] = p0;
                            ro[QStringLiteral("phases")] = phases;
                        }
                        stacks << QJsonObject{{QStringLiteral("id"), it.id}, {QStringLiteral("title"), it.title},
                                              {QStringLiteral("items"), QJsonArray{it.id}}, {QStringLiteral("loose"), true},
                                              {rd.held ? QStringLiteral("held") : QStringLiteral("ready"), ro}};
                    }
                // Every stack's and loose item's integration view, also on
                // its stacks[] entry when it has one.
                const QJsonArray views = integrationViews(root, items, def, &*refs, *cache, wantStack, refresh, &next);
                QHash<QString, QJsonObject> viewOf;
                for (const QJsonValue& v : views) viewOf.insert(v.toObject().value(QStringLiteral("unit")).toString(), v.toObject());
                // A held loose item whose accepted work is all merged (a squash
                // git can't tell, so not seen above) has no PR held back: its
                // fix's own station is enough.
                auto looseMerged = [&](const QJsonObject& so) {
                    if (!so.value(QStringLiteral("loose")).toBool() || !so.contains(QStringLiteral("held"))) return false;
                    const QJsonArray its = viewOf.value(so.value(QStringLiteral("id")).toString()).value(QStringLiteral("items")).toArray();
                    return !its.isEmpty() && std::all_of(its.cbegin(), its.cend(), [](const QJsonValue& v) {
                        const QString in = v.toObject().value(QStringLiteral("in")).toString();
                        return in == QLatin1String("merged") || in == QLatin1String("not_accepted");
                    });
                };
                for (qsizetype i = stacks.size() - 1; i >= 0; --i)
                    if (looseMerged(stacks[i].toObject())) stacks.removeAt(i);
                for (qsizetype i = 0; i < stacks.size(); ++i) {
                    QJsonObject so = stacks[i].toObject();
                    if (const auto v = viewOf.constFind(so.value(QStringLiteral("id")).toString()); v != viewOf.cend()) {
                        so[QStringLiteral("integration")] = *v;
                        // Keep ready.merged true even after the local queue/* branch
                        // is deleted, as long as integration sees all accepted commits on main.
                        if (v->value(QStringLiteral("status")).toString() == QLatin1String("merged") &&
                            so.contains(QStringLiteral("ready"))) {
                            QJsonObject ro = so.value(QStringLiteral("ready")).toObject();
                            ro[QStringLiteral("merged")] = true;
                            so[QStringLiteral("ready")] = ro;
                        }
                        stacks[i] = so;
                    }
                }
                if (!views.isEmpty()) res[QStringLiteral("integration")] = views;
                res[QStringLiteral("stacks")] = stacks;
                // Each item's overlap with the rest of the queue, also when the
                // list is narrowed (every unit's view is then read for it).
                const QHash<QString, QJsonObject> overlap = overlapViews(
                    root, items, def, *refs,
                    wantStack.isEmpty() ? views : integrationViews(root, items, def, &*refs, *cache, {}, false, nullptr), isMerged, *cache);
                if (!overlap.isEmpty()) {
                    for (qsizetype i = 0; i < out.size(); ++i) {
                        QJsonObject o = out[i].toObject();
                        if (const auto v = overlap.constFind(o.value(QStringLiteral("id")).toString()); v != overlap.cend()) {
                            o[QStringLiteral("overlap")] = *v;
                            out[i] = o;
                        }
                    }
                    res[QStringLiteral("items")] = out;
                }
                // Plans agents proposed, waiting for the person's Add.
                QJsonArray proposals;
                for (const queue::Proposal& p : queue::loadProposals(qdir))
                    if (auto preview = queue::proposalPreview(p)) proposals << *preview;
                if (!proposals.isEmpty()) res[QStringLiteral("proposals")] = proposals;
                if (!errors.isEmpty()) res[QStringLiteral("errors")] = QJsonArray::fromStringList(errors);
                return withLookups(res);
            },
            [this, c, root, refresh, callerPane = r.value(QStringLiteral("_caller_pane")).toString(), merging = queueCandidateRuns(root)](QJsonObject res) {
                if (res.contains(QStringLiteral("_leads"))) queueWatchLeads(root, res.take(QStringLiteral("_leads")).toArray());
                // A unit git now finds merged is announced.
                const QJsonObject shown =
                    res.value(QStringLiteral("item")).toObject().value(QStringLiteral("integration")).toObject();
                queueViewsRead(root, shown.isEmpty() ? res.value(QStringLiteral("integration")).toArray() : QJsonArray{shown});
                // Asked to look: what else that calls for (a target to fetch, a
                // merge to record). Or a PR nobody watches yet.
                const PrWatch watch = m_prWatch.value(root);
                const QJsonArray units = res.value(QStringLiteral("integration")).toArray();
                if (refresh || (!watch.working && !watch.nextMs &&
                                std::any_of(units.cbegin(), units.cend(), [](const QJsonValue& v) {
                                    const QJsonObject pr = v.toObject().value(QStringLiteral("pr")).toObject();
                                    const QString state = pr.value(QStringLiteral("state")).toString();
                                    return !pr.isEmpty() && (state.isEmpty() || state == QLatin1String("OPEN"));
                                })))
                    queuePrWatch(root);
                // A merge check of commits that have moved is stopped.
                for (const QJsonValue& v : res.value(QStringLiteral("integration")).toArray())
                    queueCandidateViewed(root, merging, v.toObject());
                if (!shown.isEmpty()) queueCandidateViewed(root, merging, shown);
                // What's due is looked up in the background, the reply or not.
                if (const QJsonObject l = res.take(QStringLiteral("_lookups")).toObject(); !l.isEmpty()) {
                    IntegrationLookups what;
                    what.heads = l.value(QStringLiteral("heads")).toBool();
                    for (const QJsonValue& u : l.value(QStringLiteral("prs")).toArray()) what.prUrls << u.toString();
                    queueIntegrationLookUp(root, what);
                }
                if (!c || c->closed()) return;
                if (res.contains(QStringLiteral("error"))) return c->reply(qFail(res.value(QStringLiteral("error")).toString()));
                // The worker's and its reviewer's panes, for the panel's Open;
                // and the background shells its turn ended with, while it runs.
                const QString reviewMode = queue::reviewModeName(queue::reviewModeOf({}, m_config->queueReview()));
                const bool whole = res.contains(QStringLiteral("item"));
                auto withPane = [this, root, reviewMode, whole](QJsonObject o) {
                    if (const auto q = m_queues.constFind(root);
                        q != m_queues.cend() && o.value(QStringLiteral("state")).toString() == QLatin1String("running"))
                        if (const int n = q->shells.value(o.value(QStringLiteral("id")).toString()); n > 0)
                            o[QStringLiteral("shells")] = n;
                    const QString task = o.value(QStringLiteral("task")).toString();
                    const taskboard::Worker* w =
                        m_tasks.contains(task) ? m_tasks[task].worker(o.value(QStringLiteral("worker_id")).toString()) : nullptr;
                    if (w && !w->paneId.isEmpty() && findSessionByPaneId(w->paneId)) o[QStringLiteral("pane")] = w->paneId;
                    const QString reviewer = o.value(QStringLiteral("reviewer")).toString();
                    const taskboard::Worker* rw =
                        !reviewer.isEmpty() && m_tasks.contains(task) ? m_tasks[task].worker(reviewer) : nullptr;
                    if (rw && !rw->paneId.isEmpty() && findSessionByPaneId(rw->paneId))
                        o[QStringLiteral("reviewer_pane")] = rw->paneId;
                    QJsonObject lastChecks;
                    // Why its checks came to what they did, and what to do next:
                    // one object the panel and cortland-ctl both say (queueexplain.h).
                    if (o.contains(QStringLiteral("_checks_facts"))) {
                        QJsonObject f = o.take(QStringLiteral("_checks_facts")).toObject();
                        const QJsonObject last = f.take(QStringLiteral("_last")).toObject();
                        const int n = f.take(QStringLiteral("_attempts")).toInt();
                        const DaemonSession* ws = w ? findSessionByPaneId(w->paneId) : nullptr;
                        f[QStringLiteral("worker_pane")] = ws && !ws->exited;
                        if (const auto q = m_queues.constFind(root); q != m_queues.cend())
                            f[QStringLiteral("updating")] = q->updating.contains(o.value(QStringLiteral("id")).toString());
                        o[QStringLiteral("checks_explain")] = queue::checksExplain(o, last, n, f);
                        lastChecks = last;
                    }
                    // How it was verified (queueverification.h), from what's here already.
                    const QString review = o.value(QStringLiteral("review")).toString();
                    o[QStringLiteral("verification")] =
                        queue::verification(o, lastChecks, review.isEmpty() ? reviewMode : review, whole);
                    // What you're asked of one that's yours to decide.
                    const int pictures = o.take(QStringLiteral("_pictures")).toInt();
                    const QJsonArray said = o.take(QStringLiteral("_reviews")).toArray();
                    if (const QJsonObject ask = queue::reviewAsk(o, said, pictures); !ask.isEmpty()) o[QStringLiteral("ask")] = ask;
                    // Move to draft: offered while nothing stands in the way
                    // now; else why not (the panel says it if you try anyway).
                    if (o.contains(QStringLiteral("_unready_blocker"))) {
                        QString why = o.take(QStringLiteral("_unready_blocker")).toString();
                        if (why.isEmpty()) why = queueUnreadyLiveError(root, o.value(QStringLiteral("id")).toString());
                        if (why.isEmpty()) o[QStringLiteral("unready")] = true;
                        else o[QStringLiteral("unready_note")] = why;
                    }
                    // Resume (docs/queue.md, "Resume"): its worker's session
                    // gone, and nothing stands in the way; else why not.
                    if (o.contains(QStringLiteral("resume_blocker"))) {
                        QString why = o.take(QStringLiteral("resume_blocker")).toString();
                        if (why.isEmpty())
                            if (const auto it = queue::loadItem(queue::queueDir(root), o.value(QStringLiteral("id")).toString()))
                                why = queueResumeError(root, *it);
                        if (why.isEmpty()) o[QStringLiteral("resumable")] = true;
                        else if (!o.contains(QStringLiteral("pane"))) o[QStringLiteral("resume_note")] = why;
                    }
                    return o;
                };
                // Who leads it: lead_pane. Not for a sandboxed caller that may
                // not see that pane.
                auto withLead = [this, c, callerPane, root](QJsonObject o) {
                    const QJsonObject lead = queueLeadJson(root, queue::leadItem(o.take(QStringLiteral("_lead")).toObject()));
                    if (lead.isEmpty()) return o;
                    if (!c->restricted() || maySee(c, findSessionByPaneId(lead.value(QStringLiteral("pane")).toString()),
                                                   findSessionByPaneId(callerPane)))
                        o[QStringLiteral("lead_pane")] = lead;
                    return o;
                };
                // The task's latest question, when the item's reason is cut from it
                // (an older one, or a reason from elsewhere, isn't what it waits on).
                auto latestQuestion = [](const QJsonObject& o, const QString& asked) {
                    // The item file keeps the reason on one line.
                    const QString full = asked.trimmed();
                    QString reason = o.value(QStringLiteral("reason")).toString().simplified();
                    if (reason.endsWith(QChar(0x2026))) reason.chop(1);
                    return full.simplified().startsWith(reason.trimmed()) ? full : QString();
                };
                if (res.contains(QStringLiteral("item"))) {
                    QJsonObject item = withLead(withPane(res.value(QStringLiteral("item")).toObject()));
                    // Blocked on something in the pane (a prompt, a limit, a denial):
                    // what the pane shows now, since an answer can't pick a menu option.
                    const QString kind = item.value(QStringLiteral("blocked_kind")).toString();
                    // Blocked on the worker's question (or a denial it asked
                    // about): the whole latest question, which the reason cuts short.
                    const QString qdir = queue::queueDir(root);
                    const auto cur = kind == QLatin1String("question") || kind == QLatin1String("sandbox")
                                         ? queue::loadItem(qdir, item.value(QStringLiteral("id")).toString())
                                         : std::nullopt;
                    if (cur) {
                        const auto [asked, askedAt] = queueOpenQuestion(*cur, qdir);
                        const QString question = latestQuestion(item, asked);
                        if (!question.isEmpty()) item[QStringLiteral("question")] = question;
                        if (kind == QLatin1String("question")) {
                            // Which question it is: the same words asked again are another.
                            if (!askedAt.isEmpty()) item[QStringLiteral("question_at")] = askedAt;
                            // The lead's escalation of it, and an agent's draft
                            // of your answer (Ask an agent), asked for or in.
                            if (const QJsonObject a = queueLeadAdvice(qdir, *cur); !a.isEmpty())
                                item[QStringLiteral("lead_advice")] = a;
                            if (const QJsonObject d = queueDraftJson(qdir, *cur); !d.isEmpty())
                                item[QStringLiteral("draft")] = d;
                        }
                    }
                    // In review: the lead's escalation of its verdict.
                    if (item.value(QStringLiteral("state")).toString() == QLatin1String("review"))
                        if (const auto it = queue::loadItem(qdir, item.value(QStringLiteral("id")).toString()))
                            if (const QJsonObject a = queueLeadAdvice(qdir, *it); !a.isEmpty())
                                item[QStringLiteral("lead_advice")] = a;
                    // Stopped by a host its sandbox refused, and all it refused.
                    // Not for a sandboxed caller, who may not see that pane:
                    // the lines have config.toml's lists in them.
                    const bool own = !c->restricted();
                    if (const DaemonSession* s = own ? findSessionByPaneId(item.value(QStringLiteral("pane")).toString()) : nullptr) {
                        addRefusedHosts(s, item);
                        if (s->isSandboxed())
                            item[QStringLiteral("network_mode")] =
                                Sandbox::networkMode(s->sandboxAllowNetwork(), s->sandboxHosts().has_value());
                    }
                    if (const QString host = cur ? queue::deniedHost(*cur) : QString(); !host.isEmpty()) {
                        item[QStringLiteral("denied_host")] = host;
                        // Its pane is gone, and what it was refused with it.
                        const RefusedHosts one = RefusedHosts::ofEntry(host);
                        if (own && !item.contains(QStringLiteral("refused_hosts")) && !one.isEmpty())
                            item[QStringLiteral("refused_hosts")] =
                                describeRefused(one, {}, cur->worktree, Sandbox::resolveGitCommonDir(cur->worktree));
                    }
                    if (!kind.isEmpty() && kind != QLatin1String("question")) {
                        if (const DaemonSession* s = findSessionByPaneId(item.value(QStringLiteral("pane")).toString()))
                            item[QStringLiteral("screen")] =
                                headlessvt::readVisible(s->replay.snapshot(), s->lastCols, s->lastRows, 14);
                    }
                    if (item.contains(QStringLiteral("integration")))
                        item[QStringLiteral("integration")] =
                            withPublish(root, item.value(QStringLiteral("integration")).toObject());
                    res[QStringLiteral("item")] = item;
                } else {
                    QJsonArray items;
                    for (const QJsonValue& v : res.value(QStringLiteral("items")).toArray()) items << withPane(v.toObject());
                    res[QStringLiteral("items")] = items;
                    QJsonArray led;
                    for (const QJsonValue& v : res.value(QStringLiteral("stacks")).toArray()) led << withLead(v.toObject());
                    res[QStringLiteral("stacks")] = led;
                    // Open PR at work and a fix's open pane, on each view and
                    // on its card's copy of it.
                    if (!m_queues[root].publishes.isEmpty() || !m_fixes.value(root).branches.isEmpty()) {
                        QJsonArray views, stacks;
                        for (const QJsonValue& v : res.value(QStringLiteral("integration")).toArray())
                            views << withPublish(root, v.toObject());
                        for (const QJsonValue& v : res.value(QStringLiteral("stacks")).toArray()) {
                            QJsonObject so = v.toObject();
                            if (so.contains(QStringLiteral("integration")))
                                so[QStringLiteral("integration")] =
                                    withPublish(root, so.value(QStringLiteral("integration")).toObject());
                            stacks << so;
                        }
                        if (!views.isEmpty()) res[QStringLiteral("integration")] = views;
                        res[QStringLiteral("stacks")] = stacks;
                    }
                    if (res.contains(QStringLiteral("proposals"))) {
                        QJsonArray proposals;
                        for (const QJsonValue& v : res.value(QStringLiteral("proposals")).toArray())
                            proposals << queueProposalLive(v.toObject());
                        res[QStringLiteral("proposals")] = proposals;
                    }
                    const QueueRunner& q = m_queues[root];
                    if (!q.dropErrors.isEmpty()) {
                        QJsonArray errors = res.value(QStringLiteral("errors")).toArray();
                        for (auto it = q.dropErrors.cbegin(); it != q.dropErrors.cend(); ++it)
                            errors << QStringLiteral("%1: %2").arg(it.key(), it.value());
                        res[QStringLiteral("errors")] = errors;
                    }
                }
                c->reply(qOk(res));
            });
        return;
    }

    // Merge readiness (docs/queue.md): the accepted work's checks combined
    // with its target, as you ask; or, with `cancel`, stopped. It publishes
    // and merges nothing.
    if (action == QLatin1String("queue_merge_check")) {
        const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
        if (!queue::isStackId(id) && !queue::isItemId(id))
            return fail(QStringLiteral("check-merge needs a stack id (s…) or an item id (q…)"));
        if (!r.value(QStringLiteral("cancel")).toBool())
            return queueCandidateCheck(conn, root, id, r.value(QStringLiteral("wait")).toBool());
        QString unit = id;
        if (queue::isItemId(id)) {
            const auto it = queue::loadItem(qdir, id);
            if (!it) return fail(QStringLiteral("No queue item %1 in %2").arg(id, root));
            unit = queue::unitIdOf(*it, queue::loadItems(qdir));
        }
        if (!queueCandidateCancel(root, unit, QStringLiteral("you stopped it")))
            return fail(QStringLiteral("%1 has no merge check running").arg(unit));
        return reply(qOk({{QStringLiteral("unit"), unit}, {QStringLiteral("cancelled"), true}}));
    }

    // What a merge check's running command has printed so far (the
    // drawer's Show output, check-merge --wait's steps). Reads only.
    if (action == QLatin1String("queue_merge_output")) {
        const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
        if (!queue::isStackId(id) && !queue::isItemId(id))
            return fail(QStringLiteral("A merge check's output needs a stack id (s…) or an item id (q…)"));
        QString unit = id;
        if (queue::isItemId(id)) {
            const auto it = queue::loadItem(qdir, id);
            if (!it) return fail(QStringLiteral("No queue item %1 in %2").arg(id, root));
            unit = queue::unitIdOf(*it, queue::loadItems(qdir));
        }
        return reply(qOk(queueCandidateOutput(root, unit)));
    }

    // Buttons a window from before Fix with an agent still has.
    if (action == QLatin1String("queue_fix_conflicts") || action == QLatin1String("queue_repair_pr"))
        return fail(QStringLiteral("Nothing was added: Fix with an agent replaced %1. Restart Cortland to get the new button")
                        .arg(action == QLatin1String("queue_repair_pr") ? QStringLiteral("Repair PR") : QStringLiteral("Fix conflicts")));
    // Start a fix: the worktree, command and brief of its agent (daemonqueue_fix.cpp).
    if (action == QLatin1String("queue_start_fix"))
        return queueStartFix(conn, root, r.value(QStringLiteral("id")).toString().trimmed().toLower());
    // Re-run CI on a card (daemonqueue_rerun.cpp).
    if (action == QLatin1String("queue_rerun_ci"))
        return queueRerunCi(conn, root, r.value(QStringLiteral("id")).toString().trimmed().toLower());
    // Update branch on a card (daemonqueue_update.cpp).
    if (action == QLatin1String("queue_update_branch"))
        return queueUpdateBranch(conn, root, r.value(QStringLiteral("id")).toString().trimmed().toLower());

    // The landed-work audit (docs/queue.md, "Landed work"): reads only.
    if (action == QLatin1String("queue_audit")) {
        const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
        if (!id.isEmpty() && !queue::isStackId(id) && !queue::isItemId(id))
            return fail(QStringLiteral("audit takes a stack id (s…), an item id (q…), or neither for the whole queue"));
        const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
        inBackground(this, [root, id, cache] { return landedAudit(root, id, *cache); },
                     [c](const QJsonObject& o) {
                         if (c && !c->closed()) c->reply(o);
                     });
        return;
    }

    // An item's diff, and a file its worker saved (daemonqueue_read.cpp):
    // reads only, for a client reviewing it away from the desktop.
    if (action == QLatin1String("queue_item_diff") || action == QLatin1String("queue_evidence_read")) {
        const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
        if (!queue::isItemId(id)) return fail(QStringLiteral("%1 needs an item id (q…)").arg(action));
        const bool diff = action == QLatin1String("queue_item_diff");
        const QString key = diff ? QStringLiteral("path") : QStringLiteral("name");
        const QJsonValue v = r.value(key);
        if (!v.isString() && !(diff && v.isUndefined()))
            return fail(QStringLiteral("Invalid argument: %1 must be a string").arg(key));
        const std::optional<QString> which = v.isString() ? std::optional<QString>(v.toString()) : std::nullopt;
        inBackground(this, [root, id, diff, which] { return diff ? itemDiff(root, id, which) : evidenceRead(root, id, *which); },
                     [c](const QJsonObject& o) {
                         if (c && !c->closed()) c->reply(o);
                     });
        return;
    }

    const bool hasChecks = repoHasChecks(root, m_config);

    if (action == QLatin1String("queue_add") &&
        std::any_of(std::begin(kFixKeys), std::end(kFixKeys), [&r](const char* k) { return r.contains(QLatin1String(k)); }))
        return queueAddFix(conn, r, root, agent, adder, restricted);
    if (action == QLatin1String("queue_add")) return reply(queueAdd(root, r, agent, false, adder, restricted));
    if (action == QLatin1String("queue_propose") || action.startsWith(QLatin1String("queue_proposal_")))
        return queueProposal(conn, action, r, root, agent, adder, restricted);

    // Drag to reorder: the ids in their new panel order.
    if (action == QLatin1String("queue_order")) {
        QStringList ids;
        for (const QJsonValue& v : r.value(QStringLiteral("ids")).toArray()) {
            const QString id = v.toString().trimmed().toLower();
            if (!queue::isItemId(id)) return fail(QStringLiteral("queue order takes item ids (q…)"));
            if (!ids.contains(id)) ids << id;
        }
        if (ids.isEmpty()) return fail(QStringLiteral("queue order needs the ids in their new order"));
        QList<queue::Item> items = queue::loadItems(qdir);
        for (const QString& id : ids) {
            const bool known = std::any_of(items.cbegin(), items.cend(), [&](const queue::Item& it) { return it.id == id; });
            if (!known) return fail(QStringLiteral("No queue item %1").arg(id));
        }
        const QStringList changed = queue::applyOrder(items, ids);
        QString error;
        for (const queue::Item& it : items)
            if (changed.contains(it.id) && !queue::saveItem(qdir, it, &error)) return fail(error);
        queueTick(root);
        return reply(qOk({{QStringLiteral("order"), QJsonArray::fromStringList(ids)},
                          {QStringLiteral("changed"), QJsonArray::fromStringList(changed)}}));
    }

    // "+ Add": a new spec from the template, in the folder. The watcher
    // leaves it alone until it's saved with changes, then adopts it.
    if (action == QLatin1String("queue_template")) {
        QDir().mkpath(qdir);
        const QString text = queue::newItemTemplate(QFileInfo(root).fileName());
        for (int n = 1; n < 100; ++n) {
            const QString path = QDir(qdir).filePath(queue::templateFileName(n));
            QFile f(path);
            if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly)) continue;
            f.write(text.toUtf8());
            f.close();
            return reply(qOk({{QStringLiteral("file"), path}, {QStringLiteral("root"), root}}));
        }
        return fail(QStringLiteral("Couldn't write a new item template in %1").arg(qdir));
    }

    // A Stack ready card's actions: Dismiss, Open diff (the whole stack in a
    // checkout of its branch), Open PR (you clicked it: pushes the branch,
    // creates its PR unless one is open, and answers its URL; never merges).
    if (action == QLatin1String("queue_stack_dismiss") || action == QLatin1String("queue_stack_diff") ||
        action == QLatin1String("queue_stack_pr")) {
        // A stack (s…), or a loose item (q…) as a stack of one. The default
        // branch is git's, so it's found off the event loop; the queue's
        // files are read once it's known.
        const QString sid = r.value(QStringLiteral("id")).toString().trimmed().toLower();
        // Open PR / Push to PR's preview (docs/queue.md, "Push to PR"):
        // `preview` checks everything and pushes nothing; the push after it
        // passes what it showed (expect_remote: origin's head then, "" for
        // none; expect_commit: the commit to publish), and is refused if
        // either changed meanwhile.
        const bool preview = r.value(QStringLiteral("preview")).toBool();
        Expect expect;
        expect.remote = r.contains(QStringLiteral("expect_remote"));
        expect.remoteHead = r.value(QStringLiteral("expect_remote")).toString().trimmed();
        const QString expectCommit = r.value(QStringLiteral("expect_commit")).toString().trimmed();
        // expect_base: where the card said the PR goes (the next step's
        // `expect_base`). The push is refused if it would aim anywhere else:
        // a base never changes without you seeing it.
        const QString expectBase = r.value(QStringLiteral("expect_base")).toString().trimmed();
        // A push waits for its turn on the branch it writes (refEnter), then
        // starts over from the files, as the one before it left them: the
        // second of two Open PRs finds the first one's PR and makes none.
        using Act = std::function<void(const QString& def, const RefHeld& held)>;
        auto act = std::make_shared<Act>();
        std::weak_ptr<Act> self = act;
        *act = [this, c, root, qdir, action, sid, preview, expect, expectCommit, expectBase, self](const QString& def, const RefHeld& held) {
            // A dismiss still lands if the caller hung up; only its reply is lost.
            auto replyC = [c](const QJsonObject& o) {
                if (c && !c->closed()) c->reply(o);
            };
            auto failC = [replyC](const QString& e) { replyC(qFail(e)); };
            const QList<queue::Item> all = queue::loadItems(qdir);
            std::optional<queue::Stack> st;
            std::optional<queue::Item> loose;
            queue::StackReady rd;
            QString why;
            if (queue::isStackId(sid)) {
                st = queue::loadStack(qdir, sid, &why);
                if (!st) return failC(why.isEmpty() ? QStringLiteral("No queue stack %1").arg(sid) : why);
                rd = queue::stackReady(*st, all, def);
                // Held by an open fix (a draft included): nothing is dismissed,
                // opened or pushed, whatever a card shown earlier offered.
                if (rd.held) return failC(heldText(sid, rd));
                if (!rd.ready) return failC(QStringLiteral("Stack %1 isn't ready: not every phase is accepted").arg(sid));
            } else if (queue::isItemId(sid)) {
                loose = queue::loadItem(qdir, sid, &why);
                if (!loose) return failC(why.isEmpty() ? QStringLiteral("No queue item %1").arg(sid) : why);
                // A fix (of a fix, …) of a loose item: that item's card, the
                // one PR its whole chain goes on.
                if (!loose->fixOf.isEmpty()) {
                    const QString of = queue::looseRootOf(*loose, all);
                    if (of.isEmpty() || of == sid)
                        return failC(QStringLiteral("%1 isn't ready for a PR: it's a fix of no loose item (its stack's "
                                                    "card has its PR)").arg(sid));
                    return failC(QStringLiteral("%1 is a fix of %2: its PR is %2's (use %2)").arg(sid, of));
                }
                rd = queue::looseReady(*loose, all, def);
                if (rd.held) return failC(heldText(sid, rd));
                if (!rd.ready)
                    return failC(QStringLiteral("%1 isn't ready for a PR: it isn't an accepted loose item").arg(sid));
                st = queue::Stack{};
                st->id = loose->id;
                st->title = loose->title;
            } else {
                return failC(QStringLiteral("%1 needs a stack id (s…) or an item id (q…)").arg(action));
            }
            if (action == QLatin1String("queue_stack_dismiss")) {
                QString error;
                if (loose) {
                    // For this branch at this commit: a fix accepted later
                    // brings the card back.
                    loose->prDismissed = rd.branch;
                    loose->prDismissedCommit = rd.commit;
                    if (!queue::saveItem(qdir, *loose, &error)) return failC(error);
                } else {
                    st->dismissed = rd.branch;
                    if (!queue::saveStack(qdir, *st, &error)) return failC(error);
                }
                queueChanged(root);
                QJsonObject res{{QStringLiteral("id"), sid}, {QStringLiteral("dismissed"), rd.branch}};
                if (loose && !rd.commit.isEmpty()) res[QStringLiteral("dismissed_commit")] = rd.commit;
                return replyC(qOk(res));
            }
            const bool pr = action == QLatin1String("queue_stack_pr");
            const QString branch = rd.branch, base = rd.base;
            const QString title = queue::stackPrTitle(*st);
            QString body = queue::stackPrBody(*st, rd, all);
            const queue::BaseOwner owner =
                queue::baseOwner(base, all, [&qdir](const QString& s) { return queue::loadStack(qdir, s); });
            // The PR Open PR opened before, if it did: Push to PR updates
            // that one, on its own head branch, and never makes another.
            const QString recUrl = loose ? loose->prUrl : st->prUrl;
            const QString recBranch = loose ? loose->prBranch : st->prBranch;
            const QString recPublished = loose ? loose->publishedCommit : st->publishedCommit;
            // Reject duplicate clicks before joining the branch line. Rechecked
            // on entry when another unit was changing the same branch.
            if (pr && m_queues[root].publishes.value(sid).working) {
                QJsonObject busy = qFail(QStringLiteral("%1's pull request is already being opened or updated: nothing "
                                                        "was sent again. Its card says when it's done.")
                                             .arg(sid));
                busy[QStringLiteral("code")] = QStringLiteral("publishing");
                return replyC(busy);
            }
            if (const QString ref = recUrl.isEmpty() ? branch : recBranch; pr && !preview && (!held || held->branch != ref)) {
                refEnter(root, ref, sid, [c] { return c && !c->peerGone(); },
                         [act = self.lock(), def, failC](const RefHeld& got, const QString& error) {
                             if (!got) return failC(error);
                             if (act) (*act)(def, got);
                         });
                return;
            }
            // What it publishes: the accepted commit, pinned now.
            const QString commitOf = rd.commitOf;
            const QHash<QString, QString> accepted = rd.accepted;
            queue::Item of;
            for (const queue::Item& it : all)
                if (it.id == commitOf) of = it;
            // The card showed a fix's commits (docs/queue.md, "Fix with an agent"):
            // this accepts them, if they're still what the branch has
            // (fixRefusal), once they're pushed.
            const bool accepting = pr && !of.fixStarted.isEmpty() && !rd.commit.isEmpty() && !expectCommit.isEmpty() &&
                                   expectCommit != rd.commit;
            const QString commit = accepting ? expectCommit : rd.commit;
            const QString fixFrom = accepting ? rd.commit : QString();
            if (accepting) {
                QList<queue::Item> then = all;
                for (queue::Item& it : then)
                    if (it.id == commitOf) queue::acceptFix(it, commit);
                body = queue::stackPrBody(*st, rd, then);
            }
            if (pr && !expectCommit.isEmpty() && expectCommit != commit)
                return failC(QStringLiteral("Nothing was pushed: the commit to publish changed since the preview (%1 then, "
                                            "%2 now). Preview again.")
                                 .arg(expectCommit.left(7), commit.isEmpty() ? QStringLiteral("none") : commit.left(7)));
            if (pr && !preview) {
                m_queues[root].publishes.insert(sid, {true, commit, {}});
                queueChanged(root);
            }
            inBackground(
                this,
                [root, branch, base, def, owner, pr, title, body, recUrl, recBranch, recPublished, commit, commitOf,
                 accepted, preview, expect, expectBase, qdir, sid, cache = queueIntegrationCache(), fixFrom, of,
                 pushTimeoutMs = m_queuePushTimeoutMs > 0 ? m_queuePushTimeoutMs : kGitPushTimeoutMs]() -> QJsonObject {
                    if (!branchExists(root, branch)) return {{QStringLiteral("error"), QStringLiteral("The branch %1 is gone").arg(branch)}};
                    if (!pr) {
                        // Its worktree if it's still there, else one made for it.
                        const auto wt = worktree::ensure(branch, root, worktree::Source::UntrustedBranch);
                        if (!wt.value) return {{QStringLiteral("error"), wt.error}};
                        return {{QStringLiteral("worktree"), *wt.value}, {QStringLiteral("base"), base},
                                {QStringLiteral("branch"), branch}};
                    }
                    if (QStandardPaths::findExecutable(QStringLiteral("gh")).isEmpty())
                        return {{QStringLiteral("error"), QStringLiteral("Open PR needs the GitHub CLI (gh)")}};
                    // The accepted commit, as this repository has it now; or
                    // the fix's commits on top of it.
                    auto fixRefused = [&] { return fixRefusal(root, branch, fixFrom, commit, of.worktree); };
                    QString pinned = fixFrom.isEmpty() ? pinnedHolds(root, branch, commit, commitOf, accepted) : fixRefused();
                    if (pinned.isEmpty() && !fixFrom.isEmpty()) pinned = missingAccepted(root, branch, commit, commitOf, accepted);
                    if (!pinned.isEmpty() && fixFrom.isEmpty() && !of.fixStarted.isEmpty() && !commit.isEmpty() &&
                        branchCommit(root, QStringLiteral("refs/heads/") + branch) != commit &&
                        git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), commit,
                                   QStringLiteral("refs/heads/") + branch}).ok)
                        pinned = QStringLiteral("Nothing was pushed: %1 has new commits from your fix since the card was shown. "
                                                "Look at the card again: %2 there accepts them.")
                                     .arg(branch, recUrl.isEmpty() ? QStringLiteral("Open PR") : QStringLiteral("Update PR"));
                    if (!pinned.isEmpty()) return failWith(pinned);
                    // Where it goes, asking origin itself: never a base GitHub
                    // doesn't have, and never the default branch in place of
                    // one that's waiting (that would duplicate its PR).
                    QString asked;
                    const queue::PrOnto onto =
                        queue::prOnto(base, def, owner, baseFacts(root, branch, base, def, owner, nullptr, &asked));
                    if (onto.onto.isEmpty())
                        return {{QStringLiteral("error"), asked.isEmpty() ? onto.waits : asked}};
                    if (!expectBase.isEmpty() && onto.onto != expectBase)
                        return failWith(QStringLiteral("Nothing was pushed: the PR would go onto %1 now, not %2 as shown. "
                                                       "Refresh and check where it goes.")
                                            .arg(onto.onto, expectBase));
                    auto stopped = [&] {
                        const QString stop = publishStopped(qdir, sid, def, fixFrom.isEmpty() ? commit : fixFrom);
                        return stop.isEmpty() && !fixFrom.isEmpty() ? fixRefused() : stop;
                    };
                    auto conflicts = [&] {
                        QJsonObject no = conflictRefusal(root, commit, onto.onto, *cache);
                        if (!fixFrom.isEmpty() && no.value(QStringLiteral("code")).toString() == QLatin1String("conflict"))
                            no[QStringLiteral("error")] =
                                QStringLiteral("Nothing was pushed or accepted: with your fix it still conflicts with %1. Have %2 "
                                               "merged into %3, then try again.")
                                    .arg(onto.onto, no.value(QStringLiteral("target_commit")).toString(), branch);
                        return no;
                    };
                    QJsonObject out{{QStringLiteral("branch"), branch}, {QStringLiteral("base"), onto.onto}};
                    if (!fixFrom.isEmpty()) out[QStringLiteral("fix_commits")] = countCommits(root, fixFrom, commit);
                    if (!onto.note.isEmpty()) out[QStringLiteral("note")] = onto.note;
                    if (!recUrl.isEmpty()) {
                        QJsonObject done = updatePr(root, branch, commit, onto.onto, recUrl, recBranch, recPublished, expect, preview, stopped,
                                                    conflicts, pushTimeoutMs, *cache, out);
                        // Without the merges Update branch made, which the fix was built on.
                        const QString had = done.value(QStringLiteral("remote_head")).toString();
                        if (!fixFrom.isEmpty() && onlyBaseMerges(root, fixFrom, had, onto.onto, *cache))
                            done[QStringLiteral("fix_commits")] = countCommits(root, had, commit);
                        return done;
                    }
                    out[QStringLiteral("pr_branch")] = branch;
                    out[QStringLiteral("commit")] = commit;
                    // Origin's branch of that name, as origin has it now.
                    QString remote, why;
                    if (!originHead(root, branch, &remote, &why))
                        return failWith(QStringLiteral("Couldn't push %1: %2").arg(branch, why));
                    out[QStringLiteral("remote_head")] = remote;
                    if (expect.remote && remote != expect.remoteHead)
                        return failWith(QStringLiteral("Nothing was pushed: origin's %1 moved since the preview (it had %2, "
                                                       "it has %3 now). Preview again and check what's there.")
                                            .arg(branch, shortSha(expect.remoteHead), shortSha(remote)));
                    // Only forward: a branch of that name on origin already
                    // must be in the accepted commit.
                    if (!remote.isEmpty() && remote != commit &&
                        !git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), remote, commit}).ok)
                        return failWith(QStringLiteral("Couldn't push %1: origin's %1 has commits it doesn't (pushed to "
                                                       "from elsewhere). Nothing was pushed.")
                                            .arg(branch));
                    if (const QJsonObject no = conflicts(); !no.isEmpty()) return no;
                    out[QStringLiteral("plan")] = remote == commit ? QStringLiteral("create_pr") : QStringLiteral("push_and_create_pr");
                    if (preview) {
                        out[QStringLiteral("preview")] = true;
                        out[QStringLiteral("pushed")] = false;
                        return out;
                    }
                    if (const QString why = stopped(); !why.isEmpty()) return failWith(why);
                    // The accepted commit, not the branch as it may be by now,
                    // leased on what origin had as checked. Both ends named,
                    // so push.default can't send it elsewhere.
                    QString hooks;
                    if (remote != commit) {
                        hooks = skippedByPush(root);
                        const Git push = git(root, {QStringLiteral("push"),
                                                    QStringLiteral("--force-with-lease=refs/heads/%1:%2").arg(branch, remote),
                                                    QStringLiteral("origin"), QStringLiteral("%1:refs/heads/%2").arg(commit, branch)},
                                             pushTimeoutMs);
                        if (!push.ok)
                            return failWith(QStringLiteral("Couldn't push %1: %2")
                                                .arg(branch, lastLine(push.err, QStringLiteral("git push failed"))));
                        // As push -u would: the branch follows origin's. Only
                        // when it doesn't already: git replaces .git/config on
                        // every --set-upstream-to, even with the same values,
                        // and a replaced file is no longer read-only in running
                        // sandboxes.
                        const auto tracking = [&](const QString& key) {
                            return git(root, {QStringLiteral("config"), QStringLiteral("--get"),
                                              QStringLiteral("branch.%1.%2").arg(branch, key)})
                                .out.trimmed();
                        };
                        if (tracking(QStringLiteral("remote")) != QLatin1String("origin") ||
                            tracking(QStringLiteral("merge")) != QStringLiteral("refs/heads/") + branch)
                            git(root, {QStringLiteral("branch"), QStringLiteral("--set-upstream-to=origin/") + branch, branch});
                    }
                    out[QStringLiteral("pushed")] = remote != commit;
                    if (!hooks.isEmpty()) out[QStringLiteral("hooks_skipped")] = hooks;
                    // A failure from here on says it too: the push was made.
                    const QString also = hooks.isEmpty() ? QString() : QLatin1Char(' ') + hooks;
                    confirmPublished(root, branch, commit, out);
                    // A PR already open for the branch: that one.
                    const Git view = gh(root, {QStringLiteral("pr"), QStringLiteral("view"), branch, QStringLiteral("--json"),
                                               QStringLiteral("url,state")});
                    const QJsonObject existing = QJsonDocument::fromJson(view.out.toUtf8()).object();
                    if (view.ok && existing.value(QStringLiteral("state")).toString() == QLatin1String("OPEN")) {
                        out[QStringLiteral("url")] = existing.value(QStringLiteral("url")).toString();
                        out[QStringLiteral("existing")] = true;
                        return out;
                    }
                    // A fix added while it was being pushed: no PR for it yet.
                    // Open PR finds the branch there once the fix is settled.
                    // (A commit made since on a branch with a fix started
                    // doesn't matter: what was pushed is what's accepted.)
                    if (const QString why = publishStopped(qdir, sid, def, fixFrom.isEmpty() ? commit : fixFrom); !why.isEmpty())
                        return failWith(remote == commit ? why
                                                         : QStringLiteral("%1 was pushed, but no PR was opened. %2").arg(branch, why) + also);
                    // Else it's created, from the stack's title and sign-offs.
                    const Git create = gh(root, {QStringLiteral("pr"), QStringLiteral("create"), QStringLiteral("--base"), onto.onto,
                                                 QStringLiteral("--head"), branch, QStringLiteral("--title"), title,
                                                 QStringLiteral("--body"), body});
                    QString url;
                    for (const QString& line : create.out.split(QLatin1Char('\n')))
                        if (line.trimmed().startsWith(QLatin1String("https://"))) url = line.trimmed();
                    // gh stopped for taking too long: GitHub may have made it
                    // all the same, so it's asked before this is a failure.
                    if (!create.ok && create.code < 0) {
                        const Git again = gh(root, {QStringLiteral("pr"), QStringLiteral("view"), branch,
                                                    QStringLiteral("--json"), QStringLiteral("url,state")});
                        const QJsonObject made = QJsonDocument::fromJson(again.out.toUtf8()).object();
                        if (again.ok && made.value(QStringLiteral("state")).toString() == QLatin1String("OPEN")) {
                            out[QStringLiteral("url")] = made.value(QStringLiteral("url")).toString();
                            out[QStringLiteral("existing")] = true;
                            return out;
                        }
                    }
                    if (!create.ok || url.isEmpty()) {
                        const QString why = queue::ghFailure(create.err.trimmed().isEmpty() ? create.out : create.err);
                        return {{QStringLiteral("error"), QStringLiteral("gh couldn't create the pull request: %1")
                                                              .arg(why.isEmpty() ? QStringLiteral("no URL") : why) + also}};
                    }
                    out[QStringLiteral("url")] = url;
                    out[QStringLiteral("existing")] = false;
                    return out;
                },
                [this, c, root, qdir, sid, isLoose = loose.has_value(), branch, recUrl, preview, pr, commit, commitOf, fixFrom, held](QJsonObject res) {
                    // Its card says it conflicts from now on, from what was
                    // just fetched: not a failure to keep for it as well.
                    const bool conflict = res.value(QStringLiteral("code")).toString() == QLatin1String("conflict");
                    if (conflict && preview) queueChanged(root);
                    if (pr && !preview) {
                        // A failure nobody is waiting for any more is kept for the card.
                        QueueRunner& run = m_queues[root];
                        run.publishes.remove(sid);
                        if (const QString e = res.value(QStringLiteral("error")).toString();
                            !e.isEmpty() && !conflict && (!c || c->peerGone()))
                            run.publishes.insert(sid, {false, commit, e});
                        if (!res.value(QStringLiteral("error")).toString().isEmpty()) queueChanged(root);
                    }
                    // Pushed: now the fix is accepted.
                    const bool accepts = !fixFrom.isEmpty() && !preview && !res.contains(QStringLiteral("error"));
                    if (accepts) {
                        const QString e = queueAcceptFix(root, commitOf, res.value(QStringLiteral("fix_commits")).toInt(), fixFrom, commit);
                        if (e.isEmpty()) res[QStringLiteral("accepted_commit")] = commit;
                        else res[QStringLiteral("error")] = QStringLiteral("The fix was pushed, but it isn't recorded as accepted: %1").arg(e);
                    }
                    // The PR it opened is kept on the stack (or loose item), with
                    // its head branch on origin and the branch whose commit that
                    // head has: the card says "PR opened" from then on, until a
                    // fix accepted later moves the branch. Push to PR keeps the
                    // PR and its head branch, and records the fix's branch. The
                    // published commit only once origin was read back with it.
                    const QString url = res.value(QStringLiteral("url")).toString();
                    const QString head = res.value(QStringLiteral("pr_branch")).toString();
                    const QString published = res.value(QStringLiteral("published")).toString();
                    if ((accepts || !res.contains(QStringLiteral("error"))) && !res.value(QStringLiteral("preview")).toBool() &&
                        !url.isEmpty() && !head.isEmpty()) {
                        const QString pushed = head == branch ? QString() : branch;
                        auto record = [&](auto& x) {
                            // Another PR now: what the old one had says nothing of it.
                            if (x.prUrl != url) {
                                x.publishedCommit.clear();
                                x.publishedAt.clear();
                            }
                            x.prUrl = url;
                            x.prBranch = head;
                            x.prPushed = pushed;
                            if (!published.isEmpty()) {
                                x.publishedCommit = published;
                                x.publishedAt = now();
                            }
                        };
                        QString error;
                        if (isLoose) {
                            if (auto it = queue::loadItem(qdir, sid)) {
                                record(*it);
                                queue::saveItem(qdir, *it, &error);
                            }
                        } else if (auto st = queue::loadStack(qdir, sid)) {
                            record(*st);
                            queue::saveStack(qdir, *st, &error);
                        }
                        queueChanged(root);
                    }
                    // Whatever happened, what origin and GitHub have now is
                    // looked up again (docs/queue.md, "The next step"), so the
                    // integration view says what the push did, or didn't.
                    if (!preview) {
                        IntegrationLookups again{true, {}};
                        for (const QString& u : {url, recUrl})
                            if (!u.isEmpty() && !again.prUrls.contains(u)) again.prUrls << u;
                        queueIntegrationLookUp(root, again);
                    }
                    if (!c || c->closed()) return;
                    if (res.contains(QStringLiteral("error"))) {
                        QJsonObject no = qFail(res.value(QStringLiteral("error")).toString());
                        for (const char* k : {"code", "conflict_files", "target_branch", "target_commit"})
                            if (res.contains(QLatin1String(k))) no[QLatin1String(k)] = res.value(QLatin1String(k));
                        return c->reply(no);
                    }
                    c->reply(qOk(res));
                });
        };
        inBackground(this, [root] { return defaultBranch(root); }, [act](const QString& def) { (*act)(def, {}); });
        return;
    }

    // Change lead (docs/queue.md, "Change the lead"): yours, so never from an
    // agent's pane (queue::agentMay). The panes it may go to, and the move.
    if (action == QLatin1String("queue_lead_panes")) return reply(qOk({{QStringLiteral("panes"), queueLeadCandidates()}}));
    if (action == QLatin1String("queue_set_lead")) {
        QString to;
        if (const QString e = queueLeadPaneError(r.value(QStringLiteral("pane")).toString(), &to); !e.isEmpty())
            return fail(e);
        return reply(queueSetLead(root, r.value(QStringLiteral("id")).toString().trimmed().toLower(), to));
    }

    if (action == QLatin1String("queue_new_lead"))
        return queueNewLead(conn, root, r.value(QStringLiteral("id")).toString().trimmed().toLower());

    // The rest name an item (or, for ready and drop, a stack).
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    if (action == QLatin1String("queue_unready") && queue::isStackId(id))
        return fail(QStringLiteral("Move to draft is for one item, not a stack (%1): name the item to hold").arg(id));
    QList<queue::Item> targets;
    if (queue::isStackId(id) && (action == QLatin1String("queue_ready") || action == QLatin1String("queue_drop"))) {
        QString why;
        const auto st = queue::loadStack(qdir, id, &why);
        if (!st) return fail(why);
        for (const QString& iid : st->items)
            if (auto it = queue::loadItem(qdir, iid)) targets << *it;
    } else {
        QString why;
        auto it = queue::loadItem(qdir, id, &why);
        if (!it) return fail(why.isEmpty() ? QStringLiteral("No queue item %1").arg(id) : why);
        targets << *it;
    }
    QString error;

    if (action == QLatin1String("queue_ready")) {
        QJsonArray done;
        const bool single = targets.size() == 1 && !queue::isStackId(id);
        QList<queue::Item> marked;
        for (queue::Item& it : targets) {
            if (!single && it.state != queue::State::Draft) continue;
            QString why;
            if (!queue::canMarkReady(it, hasChecks, &why)) return fail(QStringLiteral("%1: %2").arg(it.id, why));
            if (const QString bad = sandboxAllowError(it); !bad.isEmpty())
                return fail(QStringLiteral("%1: %2").arg(it.id, bad));
            queue::apply(it, queue::Event::MarkReady);
            marked << it;
            done << it.id;
        }
        // Fixes just marked ready move up their stack, in front of the first
        // item that hasn't started (queue::placeFix), so they run next; a loose
        // one goes after the newest fix in line (queue::chainLooseFix). All of
        // it is worked out before anything is saved, over the queue as it is,
        // with the items the runner is starting counted as started.
        QList<queue::Item> all = queue::loadItems(qdir);
        for (queue::Item& x : all)
            for (const queue::Item& m : marked)
                if (m.id == x.id) x = m;
        const QSet<QString> starting = m_queues.contains(root) ? m_queues.value(root).starting : QSet<QString>();
        QHash<QString, queue::State> held;
        for (queue::Item& x : all)
            if (starting.contains(x.id)) {
                held.insert(x.id, x.state);
                x.state = queue::State::Running;
            }
        QHash<QString, queue::Stack> stacks;
        QStringList rewired, fixes;
        QJsonArray moved;
        for (const queue::Item& m : marked) {
            if (m.fixOf.isEmpty()) continue;
            if (m.stack.isEmpty()) {
                for (queue::Item& x : all)
                    if (x.id == m.id) queue::chainLooseFix(x, all);
                continue;
            }
            if (!stacks.contains(m.stack)) {
                const auto st = queue::loadStack(qdir, m.stack);
                if (!st) continue;
                stacks.insert(m.stack, *st);
            }
            const queue::FixPlace place = queue::placeFix(stacks[m.stack], all, m.id);
            if (place.before.isEmpty()) continue;
            fixes << m.id;
            for (const QString& c : place.changed)
                if (c != m.id && !rewired.contains(c)) rewired << c;
            moved << QJsonObject{{QStringLiteral("id"), m.id}, {QStringLiteral("fix_of"), m.fixOf},
                                 {QStringLiteral("before"), place.before}};
        }
        for (queue::Item& x : all)
            if (held.contains(x.id)) x.state = held.value(x.id);
        // Saved so the runner, reading the files meanwhile, never sees an item
        // free to start early: first the items now waiting on a fix (blocked
        // while the fix on disk is still a draft), then the fixes, then the rest.
        QStringList order;
        for (const QString& c : rewired)
            if (!fixes.contains(c)) order << c;
        order << fixes;
        for (const queue::Item& m : marked)
            if (!order.contains(m.id)) order << m.id;
        for (const QString& sid : order)
            for (const queue::Item& x : all)
                if (x.id == sid && !queue::saveItem(qdir, x, &error)) return fail(error);
        for (const queue::Stack& st : stacks)
            if (!queue::saveStack(qdir, st, &error)) return fail(error);
        // Yours: what it runs with, as you see it now.
        for (const queue::Item& m : marked) queueTrust(root, m);
        queueTick(root);
        QJsonObject res{{QStringLiteral("ready"), done}};
        if (!moved.isEmpty()) res[QStringLiteral("moved")] = moved;
        return reply(qOk(res));
    }

    queue::Item& it = targets.first();
    const queue::Item before = it;

    // While the agent reviews, the item isn't yours yet: acting would race its
    // verdict (it lands on an accepted item, or its send back and fix items
    // apply to work you approved). Stop the reviewer first (queue_decide).
    auto underReview = [&]() -> QString {
        if (!queue::reviewing(it)) return {};
        if (m_queues[root].reviewWaiting.contains(it.id))
            return QStringLiteral("%1's review waits for a Cortland window: open one for its verdict, or decide without "
                                  "the reviewer first (Decide without the reviewer, or cortland-ctl queue decide %1)")
                .arg(it.id);
        return QStringLiteral("The agent is still reviewing %1: wait for its verdict, or stop the reviewer first "
                              "(Decide without the reviewer, or cortland-ctl queue decide %1)")
            .arg(it.id);
    };

    if (action == QLatin1String("queue_decide")) {
        if (!queue::reviewing(it))
            return fail(it.state == queue::State::Review
                            ? QStringLiteral("%1 isn't under agent review: it's yours already").arg(it.id)
                            : QStringLiteral("%1 isn't in review (it's %2)").arg(it.id, queue::stateName(it.state)));
        const QString model = it.reviewModel;
        // Its round: a reviewer still starting hasn't counted one yet.
        const int round = queue::reviewerStarted(it) ? qMax(1, it.reviewRound) : it.reviewRound + 1;
        queueStopReview(root, it, QStringLiteral("you decide without the reviewer"));
        if (!queue::saveItem(qdir, it, &error)) return fail(error);
        // In its history, so the drawer says why there's no verdict.
        QJsonArray reviews = readReviews(qdir, it.id);
        QJsonObject entry{{QStringLiteral("round"), round},
                          {QStringLiteral("verdict"), QString()},
                          {QStringLiteral("label"), QStringLiteral("stopped")},
                          {QStringLiteral("text"), QStringLiteral("You decided without the reviewer: it was stopped before its verdict.")},
                          {QStringLiteral("by"), QStringLiteral("you")},
                          {QStringLiteral("action"), QStringLiteral("stopped")},
                          {QStringLiteral("at"), now()}};
        if (!model.isEmpty()) entry[QStringLiteral("review_model")] = model;
        reviews << entry;
        writeText(reviewsPath(qdir, it.id), QString::fromUtf8(QJsonDocument(reviews).toJson(QJsonDocument::Indented)));
        if (m_tasks.contains(it.task)) saveTask(m_tasks[it.task]);
        queueChanged(root);
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)}}));
    }

    // Being updated onto its base: its branch is being rewritten, so what you'd
    // accept, send back or retry isn't there yet.
    const QString beingUpdated = m_queues[root].updating.contains(it.id)
                                     ? QStringLiteral("%1 is being updated onto its base: try again once that's done").arg(it.id)
                                     : QString();
    if (!beingUpdated.isEmpty() &&
        (action == QLatin1String("queue_accept") || action == QLatin1String("queue_send_back") ||
         action == QLatin1String("queue_retry") || action == QLatin1String("queue_allow")))
        return fail(beingUpdated);

    if (action == QLatin1String("queue_accept")) {
        // The commit the caller was looking at (queue_show's `head`): given,
        // only that one is accepted. A bad value is refused, not ignored.
        const bool expects = r.contains(QStringLiteral("expect_commit"));
        const QString expected = r.value(QStringLiteral("expect_commit")).toString().toLower();
        if (expects && !isCommitId(expected))
            return fail(QStringLiteral("Invalid argument: expect_commit must be a full commit id (40 or 64 hex digits)"));
        if (const QString e = underReview(); !e.isEmpty()) return fail(e);
        if (const queue::Transition t = queue::next(it.state, queue::Event::Accept); !t.ok()) return fail(t.error);
        // The commit you accept: the branch as it is now, read off the event
        // loop, then the accept on the item as it is by then (unchanged: the
        // same run, still in review and yours).
        const QString iid = it.id, branch = it.branch, task = it.task;
        inBackground(
            this,
            [root, branch]() -> QString {
                return branch.isEmpty() ? QString() : branchCommit(root, QStringLiteral("refs/heads/") + branch);
            },
            [this, c, root, qdir, iid, branch, task, expects, expected](const QString& commit) {
                auto answer = [c](const QJsonObject& o) {
                    if (c && !c->closed()) c->reply(o);
                };
                auto cur = queue::loadItem(qdir, iid);
                if (!cur || cur->task != task || cur->branch != branch)
                    return answer(qFail(QStringLiteral("%1 changed while it was being accepted: look again").arg(iid)));
                if (queue::reviewing(*cur))
                    return answer(qFail(QStringLiteral("The agent is reviewing %1 again: wait for its verdict").arg(iid)));
                if (m_queues[root].updating.contains(iid))
                    return answer(qFail(QStringLiteral("%1 is being updated onto its base: try again once that's done").arg(iid)));
                if (expects && commit != expected)
                    return answer(qFail(
                        commit.isEmpty()
                            ? QStringLiteral("Nothing was accepted: can't read the commit of %1's branch %2, which was to be at %3. Look again.")
                                  .arg(iid, branch.isEmpty() ? QStringLiteral("(none)") : branch, shortSha(expected))
                            : QStringLiteral("Nothing was accepted: %1's branch %2 is at %3 now, not %4. Look again.")
                                  .arg(iid, branch, shortSha(commit), shortSha(expected))));
                if (const QString e = queueAcceptItem(root, *cur, QStringLiteral("you"), {}, commit); !e.isEmpty())
                    return answer(qFail(e));
                QJsonObject out{{QStringLiteral("id"), cur->id}, {QStringLiteral("state"), queue::stateName(cur->state)},
                                {QStringLiteral("branch"), cur->branch}};
                if (!commit.isEmpty()) out[QStringLiteral("accepted_commit")] = commit;
                answer(qOk(out));
            });
        return;
    }

    if (action == QLatin1String("queue_send_back")) {
        const QString text = r.value(QStringLiteral("text")).toString().trimmed();
        if (text.isEmpty()) return fail(QStringLiteral("send-back needs your feedback"));
        // What send back needs (a worker to send it to, or one to resume),
        // checked first. In review without either, the feedback is kept.
        if (const QString e = queueSendBackError(root, it); !e.isEmpty())
            return fail(it.state == queue::State::Review ? queueKeepFeedback(root, it.id, text, e) : e);
        if (const QString e = underReview(); !e.isEmpty()) return fail(e);
        // Its worker gone: resumed, then the feedback; the reply once it runs.
        const bool resume = queueWorkerPane(it).isEmpty();
        const QString iid = it.id;
        if (const QString e = queueSendBackItem(root, it, QStringLiteral("you"), text,
                                                [c, iid, resume](const QString& e) {
                                                    if (!resume || !c || c->closed()) return;
                                                    if (!e.isEmpty()) return c->reply(qFail(e));
                                                    c->reply(qOk({{QStringLiteral("id"), iid},
                                                                  {QStringLiteral("state"), QStringLiteral("running")},
                                                                  {QStringLiteral("resumed"), true}}));
                                                });
            !e.isEmpty())
            return fail(e);
        if (resume) return;
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)}}));
    }

    if (action == QLatin1String("queue_resume")) {
        // Its gone worker, in its own conversation, worktree and sandbox
        // (docs/queue.md, "Resume"); the reply once its pane is open.
        if (const QString e = underReview(); !e.isEmpty()) return fail(e);
        const QString iid = it.id;
        queueResumeItem(root, iid, QStringLiteral("you"), {}, [c, iid](const QString& e) {
            if (!c || c->closed()) return;
            if (!e.isEmpty()) return c->reply(qFail(e));
            c->reply(qOk({{QStringLiteral("id"), iid}, {QStringLiteral("state"), QStringLiteral("running")},
                          {QStringLiteral("resumed"), true}}));
        });
        return;
    }

    if (action == QLatin1String("queue_recheck") || action == QLatin1String("queue_update_base")) {
        // Its checks again, as you ask (docs/queue.md, "Why checks failed"):
        // as the worktree is (Recheck), or after updating the branch onto
        // where its base branch is now (Update and recheck). Neither changes
        // anything you didn't press for: never the base by itself, never an
        // uncommitted file, and a failure stays until a full pass of the
        // branch as it is clears it.
        const bool update = action == QLatin1String("queue_update_base");
        if (const QString e = underReview(); !e.isEmpty()) return fail(e);
        if (it.state != queue::State::Review)
            return fail(QStringLiteral("%1 is %2: %3 is for an item in review")
                            .arg(it.id, queue::stateName(it.state), update ? QStringLiteral("update") : QStringLiteral("recheck")));
        if (it.checks.isEmpty() || it.checks == QLatin1String("none"))
            return fail(QStringLiteral("%1 has no checks to run again").arg(it.id));
        QueueRunner& run = m_queues[root];
        if (run.updating.contains(it.id)) return fail(QStringLiteral("%1 is being updated onto its base already").arg(it.id));
        if (it.worktree.isEmpty() || !QFileInfo(it.worktree).isDir())
            return fail(QStringLiteral("%1's worktree is gone: retry it instead").arg(it.id));
        if (queueWorkerPane(it).isEmpty())
            return fail(QStringLiteral("%1's worker's pane is gone, and its checks run there: resume it first").arg(it.id));
        const QString expectHead = r.value(QStringLiteral("expect_head")).toString().trimmed();
        const QString expectOnto = r.value(QStringLiteral("expect_onto")).toString().trimmed();
        const QString itemBase = it.base;
        if (update) {
            if (expectHead.isEmpty() || expectOnto.isEmpty())
                return fail(QStringLiteral("update needs expect_head and expect_onto: the branch's commit and its base "
                                           "branch's, as you were shown them (checks_explain.update)"));
            if (!it.prUrl.isEmpty())
                return fail(QStringLiteral("%1 has a PR (%2): update the PR's branch there, not under it").arg(it.id, it.prUrl));
            if (it.baseCommit.isEmpty()) return fail(QStringLiteral("%1 has no pinned base to update from").arg(it.id));
            if (const QString e = queueBuiltOnError(root, it); !e.isEmpty()) return fail(e);
            run.updating.insert(it.id);
            queueChanged(root);
        }
        const QString iid = it.id, task = it.task, reported = it.reported, wt = it.worktree, branch = it.branch,
                      from = it.baseCommit;
        struct Done {
            QString error;     // refused or failed: nothing changed
            QString outcome;   // "updated", "conflict", "refused"
            QStringList files; // what conflicted, or what's uncommitted
            QString headBefore, headAfter;
            QString onBranch;  // its base branch (the default branch when it has none)
        };
        auto work = [=, this](const RefHeld& held) {
            inBackground(
                this,
                [=]() -> Done {
                    Done d;
                    d.onBranch = itemBase.isEmpty() ? defaultBranch(root) : itemBase;
                    const QString& onBranch = d.onBranch;
                    const WorktreeStatus st = worktreeStatus(wt);
                    if (!st.ok) {
                        d.error = QStringLiteral("couldn't look at %1's worktree: %2").arg(iid, st.error);
                        d.outcome = QStringLiteral("refused");
                        return d;
                    }
                    if (!st.paths().isEmpty()) {
                        d.files = st.paths();
                        d.error = QStringLiteral("%1's worktree has uncommitted changes (%2): commit or remove them first; "
                                                 "Cortland never discards them, and checks of them wouldn't stand for its commit")
                                      .arg(iid, queue::uncommittedList(d.files));
                        d.outcome = QStringLiteral("refused");
                        return d;
                    }
                    if (!update) return d;
                    auto refused = [&](const QString& why) {
                        d.error = why;
                        d.outcome = QStringLiteral("refused");
                        return d;
                    };
                    const QString on = git(wt, {QStringLiteral("symbolic-ref"), QStringLiteral("--quiet"), QStringLiteral("--short"),
                                                QStringLiteral("HEAD")})
                                           .out.trimmed();
                    if (on != branch)
                        return refused(QStringLiteral("%1's worktree isn't on its branch %2 (it's on %3): nothing changed")
                                           .arg(iid, branch, on.isEmpty() ? QStringLiteral("a detached HEAD") : on));
                    d.headBefore = git(wt, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}).out.trimmed();
                    if (d.headBefore != expectHead)
                        return refused(QStringLiteral("%1's branch moved since you looked (it's at %2, not %3): look again")
                                           .arg(iid, d.headBefore.left(12), expectHead.left(12)));
                    const QString tip = git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                                                   QStringLiteral("refs/heads/%1^{commit}").arg(onBranch)})
                                            .out.trimmed();
                    if (tip != expectOnto)
                        return refused(QStringLiteral("%1 moved since you looked (it's at %2, not %3): look again")
                                           .arg(onBranch, tip.isEmpty() ? QStringLiteral("nothing") : tip.left(12), expectOnto.left(12)));
                    if (!git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), from, tip}).ok)
                        return refused(QStringLiteral("%1 no longer holds the pinned base %2 (rewritten?): nothing changed")
                                           .arg(onBranch, from.left(12)));
                    if (!git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), from, d.headBefore}).ok)
                        return refused(QStringLiteral("%1's branch isn't built on its pinned base %2: nothing changed")
                                           .arg(iid, from.left(12)));
                    // Its commits since the pinned base, replayed onto the base
                    // branch's commit you were shown. No autostash (it's clean),
                    // no other branch moves with it, and no hook or filter
                    // runs that an agent could have supplied.
                    worktree::Checkout checkout;
                    checkout.root = root;
                    checkout.worktree = wt;
                    checkout.commit = expectOnto;
                    checkout.since = from;
                    checkout.existing = true;
                    const auto safe = worktree::safeCheckoutArgs(checkout);
                    if (!safe.value)
                        return refused(QStringLiteral("%1 can't be updated onto %2 here, and nothing changed: %3").arg(iid, onBranch, safe.error));
                    const QStringList& safeArgs = *safe.value;
                    const Git rb = git(wt, safeArgs + QStringList{QStringLiteral("-c"), QStringLiteral("rebase.autoStash=false"),
                                                                  QStringLiteral("rebase"), QStringLiteral("--no-update-refs"),
                                                                  QStringLiteral("--onto"), expectOnto, from},
                                       120000);
                    if (rb.ok) {
                        d.outcome = QStringLiteral("updated");
                        d.headAfter = git(wt, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}).out.trimmed();
                        return d;
                    }
                    // A conflict (or any failure): put it back as it was.
                    d.files = git(wt, safeArgs + QStringList{QStringLiteral("diff"), QStringLiteral("--name-only"),
                                                             QStringLiteral("--diff-filter=U")})
                                  .out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
                    git(wt, safeArgs + QStringList{QStringLiteral("rebase"), QStringLiteral("--abort")});
                    const QString back = git(wt, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}).out.trimmed();
                    const QString reason = rb.err.trimmed().isEmpty() ? rb.out.trimmed() : rb.err.trimmed();
                    d.outcome = QStringLiteral("conflict");
                    d.error = d.files.isEmpty()
                                  ? QStringLiteral("Updating %1 onto %2 (%3) failed: %4")
                                        .arg(iid, onBranch, expectOnto.left(12), reason.section(QLatin1Char('\n'), 0, 0))
                                  : QStringLiteral("Updating %1 onto %2 (%3) conflicts in %4")
                                        .arg(iid, onBranch, expectOnto.left(12), d.files.join(QStringLiteral(", ")));
                    d.error += back == d.headBefore
                                   ? QStringLiteral(": nothing changed, the branch is still at %1. Resolve it by hand in its "
                                                    "worktree, or send it back for the worker to update.")
                                         .arg(d.headBefore.left(12))
                                   : QStringLiteral(": the branch couldn't be put back (it's at %1, was %2): look at its worktree.")
                                         .arg(back.left(12), d.headBefore.left(12));
                    return d;
                },
                [this, c, root, qdir, iid, task, reported, update, from, expectOnto, held](const Done& d) {
                    const QString& onBranch = d.onBranch;
                    auto answer = [c](const QJsonObject& o) {
                        if (c && !c->closed()) c->reply(o);
                    };
                    QueueRunner& q = m_queues[root];
                    q.updating.remove(iid);
                    if (update && d.outcome != QLatin1String("refused")) {
                        QJsonObject entry{{QStringLiteral("by"), QStringLiteral("you")}, {QStringLiteral("branch"), onBranch},
                                          {QStringLiteral("from"), from}, {QStringLiteral("onto"), expectOnto},
                                          {QStringLiteral("head_before"), d.headBefore}, {QStringLiteral("outcome"), d.outcome}};
                        if (!d.headAfter.isEmpty()) entry[QStringLiteral("head_after")] = d.headAfter;
                        if (!d.files.isEmpty()) entry[QStringLiteral("files")] = QJsonArray::fromStringList(d.files);
                        if (!d.error.isEmpty()) entry[QStringLiteral("why")] = d.error;
                        queue::appendBaseUpdate(qdir, iid, entry);
                    }
                    // What waited for its branch to settle may start now.
                    if (update) queueTick(root);
                    if (!d.error.isEmpty()) {
                        queueChanged(root);
                        return answer(qFail(d.error));
                    }
                    auto cur = queue::loadItem(qdir, iid);
                    if (!cur || cur->task != task || cur->reported != reported || cur->state != queue::State::Review ||
                        queue::reviewing(*cur)) {
                        queueChanged(root);
                        return answer(qFail(update ? QStringLiteral("%1 changed while it was updated: the branch is at %2 "
                                                                    "now; look again")
                                                         .arg(iid, d.headAfter.left(12))
                                                   : QStringLiteral("%1 changed meanwhile: look again").arg(iid)));
                    }
                    // The pinned base moves only here, as you asked, and says so.
                    if (update) cur->baseCommit = expectOnto;
                    QString error;
                    if (!queue::apply(*cur, queue::Event::Recheck, &error)) return answer(qFail(error));
                    if (!queue::saveItem(qdir, *cur, &error)) return answer(qFail(error));
                    q.checkTrigger.insert(iid, update ? QStringLiteral("update") : QStringLiteral("recheck"));
                    if (m_tasks.contains(cur->task))
                        logToTask(m_tasks[cur->task], QStringLiteral("you"), QString(), QStringLiteral("note"),
                                  update ? QStringLiteral("%1 updated onto %2 (%3, was %4): its branch is at %5 now (was %6); "
                                                          "its checks run again.")
                                               .arg(iid, onBranch, expectOnto.left(12), from.left(12), d.headAfter.left(12),
                                                    d.headBefore.left(12))
                                         : QStringLiteral("%1's checks run again, as you asked.").arg(iid));
                    queueRunChecks(root, iid);
                    queueChanged(root);
                    QJsonObject out{{QStringLiteral("id"), iid}, {QStringLiteral("state"), queue::stateName(cur->state)},
                                    {QStringLiteral("rechecking"), true}};
                    if (update) {
                        out[QStringLiteral("base_commit")] = expectOnto;
                        out[QStringLiteral("head_before")] = d.headBefore;
                        out[QStringLiteral("head_after")] = d.headAfter;
                    }
                    answer(qOk(out));
                });
        };
        if (!update) {
            work({});
            return;
        }
        // Its turn on the branch, then the item again as it is by then.
        refEnter(root, branch, iid, {}, [this, c, root, qdir, iid, task, reported, work](const RefHeld& held, const QString& error) {
            const auto cur = queue::loadItem(qdir, iid);
            QString e = error;
            if (e.isEmpty() && (!cur || cur->task != task || cur->reported != reported || cur->state != queue::State::Review ||
                                queue::reviewing(*cur)))
                e = QStringLiteral("%1 changed while it waited to be updated: nothing was done; look again").arg(iid);
            if (e.isEmpty()) e = queueBuiltOnError(root, *cur);
            if (e.isEmpty() && c && !c->peerGone()) return work(held);
            m_queues[root].updating.remove(iid);
            queueTick(root);
            queueChanged(root);
            if (c && !c->closed()) c->reply(qFail(e));
        });
        return;
    }

    if (action == QLatin1String("queue_retry") || action == QLatin1String("queue_allow")) {
        // After a sandbox denial: allow a path for this item, or re-run it
        // unsandboxed. Either way a fresh run, since a running sandbox's
        // mounts can't change.
        if (action == QLatin1String("queue_allow")) {
            const QString path = QDir::cleanPath(r.value(QStringLiteral("path")).toString().trimmed());
            if (!path.startsWith(QLatin1Char('/')) || !QFileInfo::exists(path))
                return fail(QStringLiteral("queue allow needs an existing absolute path (a host goes in allow_hosts in "
                                           "config.toml, for every sandboxed pane)"));
            // As written, and where it leads (a link to / or the home is the same
            // as naming it), as sandboxAllowError checks it at start.
            const QString canonical = QFileInfo(path).canonicalFilePath();
            if (!Sandbox::mountsWorkspace(path) || (!canonical.isEmpty() && !Sandbox::mountsWorkspace(canonical)))
                return fail(QStringLiteral("%1 would hand the sandbox your whole home: allow a folder inside it, or "
                                           "re-run the item unsandboxed")
                                .arg(path));
            if (!it.sandboxAllow.contains(path)) it.sandboxAllow << path;
        }
        if (r.value(QStringLiteral("unsandboxed")).toBool()) it.sandbox = false;
        if (!queue::apply(it, queue::Event::Retry, &error)) return fail(error);
        if (!queue::saveItem(qdir, it, &error)) return fail(error);
        queueTrust(root, it);
        // The new run gets reviews of its own (the old ones stay in its task file).
        QFile::remove(reviewsPath(qdir, it.id));
        QFile::remove(reviewStatePath(qdir, it.id));
        QFile::remove(answersPath(qdir, it.id));
        QFile::remove(unsentFeedbackPath(qdir, it.id));
        queueEndRun(root, before, true, false);
        queueMarkStale(root, it.id);
        queueTick(root);
        QJsonObject out{{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)}};
        if (!it.sandbox) out[QStringLiteral("sandbox")] = false;
        if (!it.sandboxAllow.isEmpty()) out[QStringLiteral("sandbox_allow")] = QJsonArray::fromStringList(it.sandboxAllow);
        return reply(qOk(out));
    }

    if (action == QLatin1String("queue_unready")) {
        // Move to draft (docs/queue.md, "Move to draft"): a hold on one ready
        // item that hasn't started, decided here against the item as it is
        // now (the panel's may be stale) and the runner as it is now. This
        // runs on cortlandd's event loop, as the runner's start does: either
        // the runner has it in `starting` already (its launch won: refused,
        // nothing touched), or it doesn't, and once it's a draft on disk the
        // runner's start, which reads the file again before it claims the
        // item, passes it over. Nothing else changes: its spec, order,
        // stack, fixes, after, settings; no worker stopped, no worktree.
        if (const QString e = queueUnreadyError(root, it); !e.isEmpty()) return fail(e);
        if (!queue::apply(it, queue::Event::Unready, &error)) return fail(error);
        if (!queue::saveItem(qdir, it, &error)) return fail(error);
        // The runner's why and what's startable, without it; others go on.
        queueChanged(root);
        queueTick(root);
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)}}));
    }

    if (action == QLatin1String("queue_ask_agent"))
        return queueAskAgent(conn, root, it, r.value(QStringLiteral("another")).toBool());

    if (action == QLatin1String("queue_unsent_clear")) {
        // You looked at the pane and its input box is empty: the note goes,
        // and so does what kept later mail out of that box. `look` comes
        // first and changes nothing: what Cortland knows of the box as you
        // look (`seen`), so text that came in since, yours or a message of
        // Cortland's own, isn't taken for empty too.
        const QString pane = it.unsentPane;
        DaemonSession* s = findSessionByPaneId(pane);
        if (s && s->exited) s = nullptr;
        const QString seen = s ? QStringLiteral("%1:%2:%3").arg(QCoreApplication::applicationPid())
                                     .arg(s->id).arg(s->inputBox.changes())
                               : QString();
        if (r.value(QStringLiteral("look")).toBool())
            return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("seen"), seen},
                              {QStringLiteral("draft"), s && s->inputBox.draft()}}));
        if (it.unsent.isEmpty()) return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("cleared"), false}}));
        if (s && s->inputBox.draft()) {
            const bool looked = r.contains(QStringLiteral("seen"));
            if (looked ? r.value(QStringLiteral("seen")).toString() != seen : s->inputBox.typed())
                return fail(QStringLiteral("Text may have come into pane %1's input box since you looked at it. Look again, "
                                           "then say it's empty.").arg(shortIdOf(pane)));
        }
        queue::clearUnsent(it);
        QString error;
        // Saved before any mail goes: what becomes of that mail is saved
        // after it, never under it.
        if (!queue::saveItem(qdir, it, &error)) return fail(error);
        if (s) {
            auto box = m_outbox.find(pane);
            // A message being typed right now is in the box: not cleared.
            const bool typing = box != m_outbox.end() && !box->isEmpty() && box->first().typed();
            if (!typing) {
                s->inputBox.clear();
                mailBoxEmptied(pane);  // other items' notes about that box
            }
            if (box != m_outbox.end() && !typing) {
                // Still waiting on you after this (a prompt, say): said anew.
                OutMail& next = box->first();
                next.heldReported = false;
                next.heldSinceMs = 0;
                flushOutbox(pane);
            }
        }
        queueChanged(root);
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("cleared"), true}}));
    }

    if (action == QLatin1String("queue_overrule")) {
        // Your correction of the lead's answer, to the worker.
        const QString text = r.value(QStringLiteral("text")).toString().trimmed();
        if (text.isEmpty()) return fail(QStringLiteral("overrule needs your correction"));
        if (text.size() > 20000) return fail(QStringLiteral("Keep the correction under 20000 characters"));
        // Only while the worker works on (or waits again on) the answer: once
        // it's reported, its report would be lost; Send back carries a correction then.
        if (it.state == queue::State::Review)
            return fail(QStringLiteral("%1 is in review: send it back with your correction instead").arg(it.id));
        if (it.state != queue::State::Running && it.state != queue::State::Blocked)
            return fail(QStringLiteral("%1 is %2: overrule is for a running or blocked item")
                            .arg(it.id, queue::stateName(it.state)));
        QJsonObject answered;
        for (const QJsonValue& v : readAnswers(qdir, it.id))
            if (v.toObject().value(QStringLiteral("kind")).toString() == QLatin1String("answer") &&
                v.toObject().value(QStringLiteral("by")).toString() != QLatin1String("you"))
                answered = v.toObject();
        if (answered.isEmpty()) return fail(QStringLiteral("%1's lead hasn't answered anything to overrule").arg(it.id));
        const QString pane = queueWorkerPane(it);
        if (pane.isEmpty())
            return fail(QStringLiteral("%1's worker isn't running: retry it, or send it back with your correction").arg(it.id));
        taskboard::Task& t = m_tasks[it.task];
        const taskboard::Worker* w = t.worker(it.workerId);
        deliverMail(pane, agentmail::wrap(QStringLiteral("the person"), queue::overruleText(text),
                                          {{QStringLiteral("task"), t.id}, {QStringLiteral("kind"), QStringLiteral("correction")}}),
                    {root, it.id, QStringLiteral("answer"), {}});
        logToTask(t, QStringLiteral("you"), w ? taskboard::label(*w) : QStringLiteral("worker"), QStringLiteral("overrule"),
                  queue::overruleText(text));
        appendAnswer(qdir, it.id,
                     {{QStringLiteral("by"), QStringLiteral("you")},
                      {QStringLiteral("kind"), QStringLiteral("overrule")},
                      {QStringLiteral("text"), text},
                      {QStringLiteral("overrules"), answered.value(QStringLiteral("text")).toString()}});
        queueMessaged(pane);  // blocked again on the same question: this answers it
        queueChanged(root);
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("sent"), true}}));
    }

    if (action == QLatin1String("queue_drop")) {
        const bool removeWorktree = r.value(QStringLiteral("remove_worktree")).toBool();
        QJsonArray dropped;
        const bool single = targets.size() == 1 && !queue::isStackId(id);
        // Dropping a stack's last open phase can leave it ready.
        QHash<QString, QueueStackSnap> readyBefore;
        for (const queue::Item& x : targets)
            if (!x.stack.isEmpty() && !readyBefore.contains(x.stack))
                readyBefore.insert(x.stack, queueStackSnap(root, x.stack));
        // Dropping a loose item's fix in line (at any depth) can leave its
        // card ready, on another branch.
        QList<queue::Item> looseBefore;
        for (const queue::Item& x : targets)
            if (x.stack.isEmpty() && !x.fixOf.isEmpty() && looseBefore.isEmpty()) looseBefore = queue::loadItems(qdir);
        for (queue::Item& x : targets) {
            if (!single && (x.state == queue::State::Done || x.state == queue::State::Dropped)) continue;
            const queue::Item was = x;
            if (!queueApply(root, x, queue::Event::Drop, &error)) return fail(QStringLiteral("%1: %2").arg(x.id, error));
            x.finished = now();
            if (!queue::saveItem(qdir, x, &error)) return fail(error);
            queueEndRun(root, was, removeWorktree, true);
            queueMarkStale(root, x.id);
            dropped << x.id;
        }
        for (auto s = readyBefore.cbegin(); s != readyBefore.cend(); ++s) queueStackReadyCheck(root, s.key(), s.value());
        // By the root as it was: a dropped fix is no longer in its chain.
        if (!looseBefore.isEmpty()) {
            QSet<QString> roots;
            for (const QJsonValue& d : dropped)
                for (const queue::Item& x : looseBefore)
                    if (x.id == d.toString())
                        if (const QString r = queue::looseRootOf(x, looseBefore); !r.isEmpty() && r != x.id) roots.insert(r);
            for (const QString& r : roots) queueLooseReadyCheck(root, r, looseBefore);
        }
        queueTick(root);
        return reply(qOk({{QStringLiteral("dropped"), dropped}}));
    }

    fail(QStringLiteral("Unknown command: %1").arg(action));
}

QJsonObject DaemonServer::queueAdd(const QString& root, const QJsonObject& r, bool agent, bool dropped,
                                   const QString& adder, bool restricted, const QueueAddAs& as) {
    const QString qdir = queue::queueDir(root);
    auto taken = [qdir](const QString& id) {
        return QFileInfo::exists(queue::itemPath(qdir, id)) || QFileInfo::exists(queue::stackPath(qdir, id));
    };
    const bool hasChecks = repoHasChecks(root, m_config);

    const QString text = r.value(QStringLiteral("text")).toString();
    if (text.trimmed().isEmpty() || text.size() > 200000) return qFail(QStringLiteral("queue add needs a spec"));
    // A proposal's Add is the person's: ready when their choice says so.
    const bool wantReady = r.value(QStringLiteral("ready")).toBool() && (!agent || as.person);
    QStringList after;
    for (const QJsonValue& v : r.value(QStringLiteral("after")).toArray()) after << v.toString().trimmed().toLower();
    for (const QString& a : after)
        if (!queue::isItemId(a) || !QFileInfo::exists(queue::itemPath(qdir, a)))
            return qFail(QStringLiteral("No queue item %1 to come after").arg(a));
    const QString afterModeText = r.value(QStringLiteral("after_mode")).toString();
    const std::optional<queue::AfterMode> afterMode = queue::afterModeFromName(afterModeText);
    if (!afterModeText.isEmpty() && !afterMode) return qFail(QStringLiteral("--after-mode is accept, checks or merged"));
    // From an agent's pane, nothing may widen what runs (queue::limitAgentItem):
    // what was dropped goes in the reply's note.
    QStringList limited;
    // Overrides from the command line, on top of the file's own fields.
    auto override = [&](queue::Item& it, int index) {
        const bool first = index == 0;
        if (r.contains(QStringLiteral("worker")) && !agent) it.worker = r.value(QStringLiteral("worker")).toString();
        if (agent) {
            const QStringList dropped =
                queue::limitAgentItem(it) + (r.contains(QStringLiteral("worker")) ? QStringList{QStringLiteral("--worker")}
                                                                                    : QStringList{});
            for (const QString& k : dropped)
                if (!limited.contains(k)) limited << k;
        }
        if (afterMode) it.afterMode = *afterMode;
        // The person's choices from a proposal's preview, on what the agent may set.
        if (as.person) as.person(it, index);
        if (first)
            for (const QString& a : after)
                if (!it.after.contains(a)) it.after << a;
        // Only drafts and ready come in from a file; the rest is Cortland's.
        // A dropped file is always a draft, whatever it says: it may have
        // come with a clone or pull, so marking it ready is yours.
        if (agent || dropped || (it.state != queue::State::Draft && it.state != queue::State::Ready))
            it.state = queue::State::Draft;
    };
    // Added ready by you (your queue add, or your Add on a proposal's
    // preview): what it runs with is yours.
    const bool yours = !dropped && (!agent || as.person);
    auto makeReady = [&](queue::Item& it) -> QString {
        if (!wantReady || it.state == queue::State::Ready) return {};
        QString why;
        if (!queue::canMarkReady(it, hasChecks, &why)) return why;
        if (const QString bad = sandboxAllowError(it); !bad.isEmpty()) return bad;
        queue::apply(it, queue::Event::MarkReady);
        return {};
    };
    // The lead (docs/queue.md, "The lead"): the file's lead: (a pane id or
    // name; "none" for no lead), else the agent's pane it came from.
    auto resolveLead = [&](QString& lead) -> QString {
        const QString want = lead.trimmed();
        if (want.isEmpty()) {
            lead = adder;
            return {};
        }
        if (want.compare(QLatin1String(queue::kNoLead), Qt::CaseInsensitive) == 0) {
            lead = QLatin1String(queue::kNoLead);
            return {};
        }
        QString err;
        QString id = panenames::resolve(want, paneDirectory(nullptr, nullptr), &err);
        // A pane id stays the lead even when its pane has closed: its
        // questions then come to you.
        if (id.isEmpty() && !QUuid::fromString(want).isNull()) id = want.toLower();
        if (id.isEmpty()) return QStringLiteral("lead: %1: %2").arg(want, err);
        if (restricted && id != adder)
            return QStringLiteral("lead: from a sandboxed pane, a stack's lead is that pane or none");
        lead = id;
        return {};
    };
    // --paths is one item's; a stack's phases each name their own.
    const bool pathsGiven = r.contains(QStringLiteral("paths"));
    const QDateTime stamp = QDateTime::currentDateTimeUtc();
    auto created = [&](int i) {
        return stamp.addMSecs(i).toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'"));
    };
    auto notes = [&](QJsonObject& out, const QString& draftNote) {
        QStringList parts;
        if (as.person) return;  // the person chose those fields in the preview
        if (agent && r.value(QStringLiteral("ready")).toBool()) parts << draftNote;
        if (!limited.isEmpty())
            parts << QStringLiteral("From an agent's pane these are the person's to set, so they were left out: %1 "
                                    "(it runs sandboxed, with [queue]'s worker and reviewer)")
                         .arg(limited.join(QStringLiteral(", ")));
        if (!parts.isEmpty()) out[QStringLiteral("note")] = parts.join(QStringLiteral(". "));
    };

    // The spec is fine but its file couldn't be written (a full disk):
    // queueFolderChanged tries a dropped file again.
    auto notSaved = [](const QString& error) {
        QJsonObject res = qFail(error);
        res[QStringLiteral("not_saved")] = true;
        return res;
    };

    if (queue::isStackPlan(text)) {
        if (r.contains(QStringLiteral("fix_of"))) return qFail(QStringLiteral("--fix-of adds one item, not a stack"));
        if (pathsGiven) return qFail(QStringLiteral("--paths is for one item: in a stack plan, write paths: under each phase's heading"));
        QString why;
        auto plan = queue::parseStackPlan(text, taken, {}, &why);
        if (!plan) return qFail(why);
        if (const QString e = resolveLead(plan->stack.lead); !e.isEmpty()) return qFail(e);
        queueRecordLeadConversation(plan->stack.lead, plan->stack.leadConversation, plan->stack.leadWorkspace);
        plan->stack.leadDiscussion.clear();
        for (int i = 0; i < plan->items.size(); ++i) {
            queue::Item& it = plan->items[i];
            it.lead = plan->stack.lead;
            it.leadConversation = plan->stack.leadConversation;
            it.leadWorkspace = plan->stack.leadWorkspace;
            it.leadDiscussion.clear();  // the plan's own doesn't count
            override(it, i);
            it.created = created(i);
            if (const QString e = queue::plannedPathsError(it); !e.isEmpty()) return qFail(QStringLiteral("%1: %2").arg(it.title, e));
            if (const QString e = makeReady(it); !e.isEmpty()) return qFail(QStringLiteral("%1: %2").arg(it.title, e));
        }
        if (as.dryRun) return qOk({{QStringLiteral("title"), plan->stack.title}, {QStringLiteral("phases"), int(plan->items.size())}});
        QString error;
        if (!queue::createStack(qdir, plan->stack, &error)) return notSaved(error);
        QJsonArray ids;
        for (const queue::Item& it : plan->items) {
            if (!queue::createItem(qdir, it, &error)) {
                // All of it or none: what was saved would be added again on the next try.
                for (const QJsonValue& id : std::as_const(ids)) QFile::remove(queue::itemPath(qdir, id.toString()));
                QFile::remove(queue::stackPath(qdir, plan->stack.id));
                return notSaved(error);
            }
            ids << it.id;
        }
        for (const queue::Item& it : plan->items)
            if (yours && it.state == queue::State::Ready) queueTrust(root, it);
        QJsonObject out{{QStringLiteral("stack"), plan->stack.id}, {QStringLiteral("items"), ids},
                        {QStringLiteral("state"), queue::stateName(plan->items.first().state)},
                        {QStringLiteral("dir"), qdir}};
        if (const QString lead = plan->stack.lead; !lead.isEmpty() && lead != QLatin1String(queue::kNoLead))
            out[QStringLiteral("lead")] = lead;
        notes(out, QStringLiteral("Added as drafts: items from an agent's pane always are"));
        queueTick(root);
        return qOk(out);
    }

    queue::Item it;
    if (text.startsWith(QLatin1String("---"))) {
        QString why;
        auto parsed = queue::parseItem(text, QString(), &why);
        if (!parsed) return qFail(why);
        it = *parsed;
    } else {
        it.body = text.trimmed() + QLatin1Char('\n');
    }
    it.id = queue::newItemId(taken);
    if (it.id.isEmpty()) return qFail(QStringLiteral("Couldn't choose an item id"));
    if (r.contains(QStringLiteral("title"))) it.title = r.value(QStringLiteral("title")).toString().simplified();
    if (it.title.isEmpty()) it.title = queue::titleFromSpec(it.body);
    if (it.title.isEmpty()) return qFail(QStringLiteral("queue add needs a spec"));
    if (r.contains(QStringLiteral("done_when"))) it.doneWhen = r.value(QStringLiteral("done_when")).toString().trimmed();
    if (it.doneWhen.isEmpty()) it.doneWhen = QStringLiteral("verify");
    if (pathsGiven) {
        it.paths.clear();
        for (const QJsonValue& v : r.value(QStringLiteral("paths")).toArray()) {
            const QString path = queue::plannedPath(v.toString());
            it.paths << (path.isEmpty() ? v.toString() : path);
        }
        it.paths.removeDuplicates();
    }
    if (const QString e = queue::plannedPathsError(it); !e.isEmpty()) return qFail(e);
    if (r.contains(QStringLiteral("tests"))) {
        it.tests.clear();
        for (const QJsonValue& v : r.value(QStringLiteral("tests")).toArray())
            if (const QString t = v.toString().simplified(); !t.isEmpty() && !it.tests.contains(t)) it.tests << t;
    }
    override(it, 0);
    it.created = created(0);

    std::optional<queue::Item> owner;
    std::optional<queue::Stack> stack;
    const QString fixOf = r.value(QStringLiteral("fix_of")).toString().trimmed().toLower();
    if (!fixOf.isEmpty()) {
        QString why;
        owner = queue::loadItem(qdir, fixOf, &why);
        if (!owner) return qFail(why);
        if (!owner->stack.isEmpty()) {
            stack = queue::loadStack(qdir, owner->stack, &why);
            if (!stack) return qFail(why);
        }
        const QList<queue::Item> all = queue::loadItems(qdir);
        queue::addFix(*owner, it, stack ? &*stack : nullptr, all);
        if (wantReady) queue::chainLooseFix(it, all);
        if (!r.contains(QStringLiteral("title"))) it.title = QStringLiteral("Fix: %1").arg(owner->title);
    }
    // A fix item is its owner's lead's, whoever adds it (its worker, its reviewer).
    if (owner && it.lead.trimmed().isEmpty()) {
        it.lead = owner->lead;
        it.leadConversation = owner->leadConversation;
        it.leadWorkspace = owner->leadWorkspace;
        it.leadDiscussion = owner->leadDiscussion;
    } else if (const QString e = resolveLead(it.lead); !e.isEmpty()) {
        return qFail(e);
    } else {
        queueRecordLeadConversation(it.lead, it.leadConversation, it.leadWorkspace);
        it.leadDiscussion.clear();
    }
    if (const QString e = makeReady(it); !e.isEmpty()) return qFail(e);
    if (as.dryRun) return qOk({{QStringLiteral("title"), it.title}, {QStringLiteral("phases"), 1}});
    QString error;
    if (!queue::createItem(qdir, it, &error)) return notSaved(error);
    if (yours && it.state == queue::State::Ready) queueTrust(root, it);
    if (owner && !queue::saveItem(qdir, *owner, &error)) return qFail(error);
    if (stack && !queue::saveStack(qdir, *stack, &error)) return qFail(error);
    QJsonObject out{{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)},
                    {QStringLiteral("file"), queue::itemPath(qdir, it.id)}};
    if (!queue::leadOf(it).isEmpty()) out[QStringLiteral("lead")] = queue::leadOf(it);
    if (!it.stack.isEmpty()) out[QStringLiteral("stack")] = it.stack;
    if (!it.after.isEmpty()) out[QStringLiteral("after")] = QJsonArray::fromStringList(it.after);
    notes(out, QStringLiteral("Added as a draft: items from an agent's pane always are"));
    queueTick(root);
    return qOk(out);
}

// --- Proposed plans (docs/queue.md, "Proposed plans") ------------------------------

QJsonObject DaemonServer::queueProposalLive(QJsonObject o) const {
    const QString pane = o.value(QStringLiteral("pane")).toString();
    const DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane);
    const bool open = s && !s->exited;
    o[QStringLiteral("pane_open")] = open;
    if (open) o[QStringLiteral("pane_label")] = senderLabel(pane);
    // What the preview's pickers start from: [queue]'s, and what's installed.
    const QString worker = m_config->queueWorker();
    o[QStringLiteral("default_worker")] = worker;
    o[QStringLiteral("default_reviewer")] = m_config->queueReviewer().trimmed().isEmpty()
                                                ? queue::defaultReviewer(worker, cliInstalled)
                                                : m_config->queueReviewer().trimmed();
    o[QStringLiteral("default_review")] = queue::reviewModeName(queue::reviewModeOf({}, m_config->queueReview()));
    o[QStringLiteral("hands_off")] = queue::defaultHandsOff(m_config->queueReview());
    o[QStringLiteral("modes")] = queue::handsOffJson();
    const QStringList choices = queue::agentChoices(cliInstalled);
    o[QStringLiteral("choices")] = QJsonArray::fromStringList(choices);
    // Who reviews each worker when the reviewer is left to [queue].
    QStringList workers = choices;
    workers << worker;
    for (const QJsonValue& ph : o.value(QStringLiteral("phases")).toArray())
        workers << ph.toObject().value(QStringLiteral("suggested")).toObject().value(QStringLiteral("worker")).toString();
    QJsonObject autoReviewer;
    for (const QString& w : workers)
        if (!w.trimmed().isEmpty())
            autoReviewer[w.trimmed()] = m_config->queueReviewer().trimmed().isEmpty() ? queue::defaultReviewer(w, cliInstalled)
                                                                                     : m_config->queueReviewer().trimmed();
    o[QStringLiteral("auto_reviewer")] = autoReviewer;
    return o;
}

void DaemonServer::queueProposal(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& root,
                                 bool agent, const QString& adder, bool restricted) {
    const QString qdir = queue::queueDir(root);
    auto reply = [conn](const QJsonObject& o) { conn->reply(o); };
    auto fail = [conn](const QString& e) { conn->reply(qFail(e)); };

    if (action == QLatin1String("queue_propose")) {
        for (const char* k : {"fix_of", "after", "worker", "ready", "title", "done_when", "after_mode", "paths", "tests", "distinct", "uncertain", "check"})
            if (r.contains(QLatin1String(k)))
                return fail(QStringLiteral("queue propose takes the plan only (--file plan.md or -): its fields go "
                                           "in its front matter"));
        const QString text = r.value(QStringLiteral("text")).toString();
        // Validated as queue add would take it from this pane; nothing is created.
        const QJsonObject check = queueAdd(root, {{QStringLiteral("text"), text}}, agent, false, adder, restricted,
                                           QueueAddAs{true, {}});
        if (!check.value(QStringLiteral("ok")).toBool()) return reply(check);
        queue::Proposal p;
        p.id = queue::newProposalId([&](const QString& id) { return QFileInfo::exists(queue::proposalPath(qdir, id)); });
        if (p.id.isEmpty()) return fail(QStringLiteral("Couldn't choose a proposal id"));
        p.pane = adder;
        p.restricted = restricted;
        p.text = text;
        p.created = now(true);
        QString error;
        if (!queue::saveProposal(qdir, p, &error)) return fail(error);
        // One pending plan per pane: this one replaces what it proposed before.
        QJsonArray replaced;
        if (!p.pane.isEmpty())
            for (const queue::Proposal& old : queue::loadProposals(qdir))
                if (old.id != p.id && old.pane == p.pane && queue::removeProposal(qdir, old.id)) replaced << old.id;
        queueChanged(root);
        const QJsonObject res = check.value(QStringLiteral("result")).toObject();
        QJsonObject out{{QStringLiteral("proposal"), p.id},
                        {QStringLiteral("title"), res.value(QStringLiteral("title"))},
                        {QStringLiteral("phases"), res.value(QStringLiteral("phases"))},
                        {QStringLiteral("file"), queue::proposalPath(qdir, p.id)},
                        {QStringLiteral("note"),
                         QStringLiteral("Proposed: the person previews it in the queue panel, chooses the workers, "
                                        "reviewers and how hands-off, and adds it. Nothing is added until they do. "
                                        "If they want changes, it comes to this pane; propose again to replace it")}};
        if (!replaced.isEmpty()) out[QStringLiteral("replaced")] = replaced;
        return reply(qOk(out));
    }

    // The rest is the person's, from the panel (agentMay refuses agents).
    if (agent) return fail(QStringLiteral("Not from an agent's pane: adding a proposed plan is the person's"));
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    QString why;
    const std::optional<queue::Proposal> p = queue::loadProposal(qdir, id, &why);
    if (!p) return fail(why);
    const DaemonSession* s = p->pane.isEmpty() ? nullptr : findSessionByPaneId(p->pane);
    const bool live = s && !s->exited;
    // `item`: the first item it added, which the Queue flags if the message
    // can't be confirmed (proposal_added).
    auto tellPane = [&](const QString& kind, const QString& text, const QString& item = {}) {
        if (!live) return;
        deliverMail(p->pane, agentmail::wrap(QStringLiteral("the person"), text,
                                             {{QStringLiteral("proposal"), p->id}, {QStringLiteral("kind"), kind}}),
                    item.isEmpty() ? MailTag{} : MailTag{root, item, QStringLiteral("proposal"), {}});
    };

    if (action == QLatin1String("queue_proposal_discard")) {
        if (!queue::removeProposal(qdir, p->id)) return fail(QStringLiteral("Couldn't remove proposed plan %1").arg(p->id));
        queueChanged(root);
        return reply(qOk({{QStringLiteral("proposal"), p->id}, {QStringLiteral("discarded"), true}}));
    }

    if (action == QLatin1String("queue_proposal_change")) {
        if (!live)
            return fail(QStringLiteral("The pane that proposed %1 is closed: Add it as it is, or Discard it").arg(p->id));
        const QString text = r.value(QStringLiteral("text")).toString().trimmed();
        tellPane(QStringLiteral("proposal_change"),
                 QStringLiteral("The person wants changes%1\n\n(To your proposed plan %2. Propose the revised plan with "
                                "cortland-ctl queue propose; it replaces this one.)")
                     .arg(text.isEmpty() ? QStringLiteral(".") : QStringLiteral(": ") + text, p->id));
        return reply(qOk({{QStringLiteral("proposal"), p->id}, {QStringLiteral("sent"), true},
                          {QStringLiteral("pane"), p->pane}}));
    }

    if (action != QLatin1String("queue_proposal_add")) return fail(QStringLiteral("Unknown command: %1").arg(action));

    // The person's choices. A hands-off mode sets review, after_mode and
    // whether every phase is marked ready; review and after_mode given on
    // their own win over it. A phase the plan has waiting for a merge keeps
    // that whatever the mode: it's where the work starts, not how hands-off.
    std::optional<queue::HandsOff> mode;
    if (const QString m = r.value(QStringLiteral("mode")).toString(); !m.isEmpty()) {
        mode = queue::handsOffMode(m);
        if (!mode) return fail(QStringLiteral("mode is check, signoff or overnight"));
    }
    std::optional<queue::ReviewMode> review = mode ? std::optional(mode->review) : std::nullopt;
    if (r.contains(QStringLiteral("review"))) {
        review = queue::reviewModeFromName(r.value(QStringLiteral("review")).toString());
        if (!review) return fail(QStringLiteral("review is suggest, send_back, accept or off"));
    }
    std::optional<queue::AfterMode> afterMode = mode ? std::optional(mode->afterMode) : std::nullopt;
    if (r.contains(QStringLiteral("after_mode"))) {
        afterMode = queue::afterModeFromName(r.value(QStringLiteral("after_mode")).toString());
        if (!afterMode) return fail(QStringLiteral("after_mode is accept, checks or merged"));
    }
    const bool sandbox = r.value(QStringLiteral("sandbox")).toBool(true);
    const bool ready = mode ? mode->ready : r.value(QStringLiteral("ready")).toBool();
    // Worker and reviewer per phase: phases[i]'s, else the request's, else
    // what the agent suggested when it's one of Cortland's choices (what the
    // preview preselects); "" is [queue]'s. A suggestion that isn't listed
    // is never taken unasked: the person didn't see it in full.
    const auto preview = queue::proposalPreview(*p, &why);
    if (!preview) return fail(why);
    const QJsonArray phases = preview->value(QStringLiteral("phases")).toArray();
    const QJsonArray chosen = r.value(QStringLiteral("phases")).toArray();
    // Listed, as the preview's listed() has it: [queue]'s default worker or
    // reviewer, an installed choice, or who reviews a worker by default.
    const QJsonObject offered = queueProposalLive(*preview);
    QSet<QString> listed{offered.value(QStringLiteral("default_worker")).toString().trimmed(),
                         offered.value(QStringLiteral("default_reviewer")).toString().trimmed()};
    for (const QJsonValue& c : offered.value(QStringLiteral("choices")).toArray()) listed << c.toString().trimmed();
    for (const QJsonValue& c : offered.value(QStringLiteral("auto_reviewer")).toObject()) listed << c.toString().trimmed();
    listed.remove(QString());
    QStringList notTaken;
    auto pick = [&](int i, const QString& key) {
        const QJsonObject c = chosen.at(i).toObject();
        if (c.contains(key)) return c.value(key).toString().trimmed();
        if (r.contains(key)) return r.value(key).toString().trimmed();
        const QString s = phases.at(i).toObject().value(QStringLiteral("suggested")).toObject().value(key).toString().trimmed();
        if (s.isEmpty() || listed.contains(s)) return s;
        notTaken << QStringLiteral("phase %1's %2 %3").arg(i + 1).arg(key, s);
        return QString();
    };
    auto person = [&](queue::Item& it, int i) {
        it.worker = pick(i, QStringLiteral("worker"));
        it.reviewBy = pick(i, QStringLiteral("review_by"));
        if (review) it.review = queue::reviewModeName(*review);
        if (afterMode && (r.contains(QStringLiteral("after_mode")) || it.afterMode != queue::AfterMode::Merged))
            it.afterMode = *afterMode;
        it.sandbox = sandbox;
    };
    // The proposing pane leads it, while it's open; else nobody does.
    QJsonObject res = queueAdd(root, {{QStringLiteral("text"), p->text}, {QStringLiteral("ready"), ready}}, true, false,
                               live ? p->pane : QString(), live && p->restricted, QueueAddAs{false, person});
    if (!res.value(QStringLiteral("ok")).toBool()) return reply(res);
    queue::removeProposal(qdir, p->id);
    QJsonObject out = res.value(QStringLiteral("result")).toObject();
    out[QStringLiteral("proposal")] = p->id;
    if (mode) out[QStringLiteral("mode")] = mode->key;
    QStringList notes;
    for (int i = 0; i < phases.size(); ++i)
        if (phases.at(i).toObject().value(QStringLiteral("suggested")).toObject().contains(QStringLiteral("weakened_tests")))
            notes << QStringLiteral("The agent asked for weakened_tests: allow on phase %1, which is yours to set: it was left "
                                    "out. To allow it, add it to the item's file and mark the item ready")
                         .arg(i + 1);
    if (!notTaken.isEmpty())
        notes <<
            QStringLiteral("Not one of Cortland's choices, so [queue]'s was used instead of the agent's suggestion: %1. "
                           "To run it anyway, name it with --worker or --review-by")
                .arg(notTaken.join(QStringLiteral("; ")));
    if (!notes.isEmpty()) out[QStringLiteral("note")] = notes.join(QStringLiteral(". "));
    res[QStringLiteral("result")] = out;
    const QJsonArray ids = out.contains(QStringLiteral("items")) ? out.value(QStringLiteral("items")).toArray()
                                                                  : QJsonArray{out.value(QStringLiteral("id"))};
    QStringList idList;
    for (const QJsonValue& v : ids) idList << v.toString();
    tellPane(QStringLiteral("proposal_added"),
             QStringLiteral("The person added your proposed plan %1 to the queue: %2%3.%4")
                 .arg(p->id, out.contains(QStringLiteral("stack")) ? out.value(QStringLiteral("stack")).toString() + QStringLiteral(" (")
                                                                   : QString(),
                      idList.join(QStringLiteral(", ")) + (out.contains(QStringLiteral("stack")) ? QStringLiteral(")") : QString()),
                      out.value(QStringLiteral("lead")).toString() == p->pane
                          ? QStringLiteral(" You lead it: its workers' questions come to this pane first.")
                          : QString()),
             idList.isEmpty() ? QString() : idList.first());
    queueChanged(root);
    reply(res);
}

QString DaemonServer::queueBuiltOnError(const QString& root, const queue::Item& it) const {
    const QSet<QString> starting = m_queues.value(root).starting;
    for (const queue::Item& x : queue::loadItems(queue::queueDir(root))) {
        if (x.id == it.id) continue;
        if (x.base == it.branch && queue::started(x.state))
            return QStringLiteral("%1 started on %2's branch already: updating it would leave %1 behind").arg(x.id, it.id);
        if (starting.contains(x.id) && x.after.contains(it.id))
            return QStringLiteral("%1 is starting after %2: updating it would leave %1 behind").arg(x.id, it.id);
    }
    return {};
}

QString DaemonServer::queueUnreadyError(const QString& root, const queue::Item& it) const {
    if (const QString e = queue::unreadyBlocker(it); !e.isEmpty()) return e;
    return queueUnreadyLiveError(root, it.id);
}

QString DaemonServer::queueUnreadyLiveError(const QString& root, const QString& id) const {
    queue::Item it;
    it.id = id;
    if (const auto q = m_queues.constFind(root); q != m_queues.cend()) {
        if (q->starting.contains(it.id))
            return QStringLiteral("The runner is starting %1 already (its worktree and worker are being set up): it "
                                  "stays ready and runs. Drop it, or wait for its review")
                .arg(it.id);
        if (q->checking.contains(it.id) || q->committing.contains(it.id) || q->reviewStarting.contains(it.id) ||
            q->updating.contains(it.id) || q->workerGoing.contains(it.id) || q->resuming.contains(it.id) ||
            q->resumeWaiting.contains(it.id) || q->windowWaiting.contains(it.id))
            return QStringLiteral("%1 has work of a run still going: it stays as it is").arg(it.id);
    }
    for (const taskboard::Task& t : m_tasks)
        if (t.queueItem == it.id && t.leadPane == kLeadPrefix + root && !t.done)
            return QStringLiteral("%1 has a task still open (%2): it stays as it is").arg(it.id, t.id);
    return {};
}

}  // namespace cortlandd
