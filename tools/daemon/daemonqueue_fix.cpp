// Fix with an agent (docs/queue.md): queue_start_fix finds what's
// wrong with a unit's PR and answers with a worktree on the PR's own branch
// and the agent to open there. What that agent commits is noticed here, and
// Update PR accepts it (queue_stack_pr, daemonqueue_rpc.cpp). It never pushes.

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "config.h"
#include "ipcserver.h"
#include "queue.h"
#include "queuecandidate.h"
#include "taskboard.h"
#include "worktrees.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QPointer>
#include <QTimer>

#include <algorithm>
#include <memory>

namespace cortlandd {

using namespace daemonqueue;

namespace {

QString realPath(const QString& p) {
    const QString real = QFileInfo(p).canonicalFilePath();
    return real.isEmpty() ? QDir::cleanPath(p) : real;
}

bool ancestor(const QString& root, const QString& a, const QString& b) {
    return git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), a, b}).ok;
}

// Why `branch`'s checkouts can't be left as they are: uncommitted changes,
// and where. `worktree`: the item's own, looked at too while it's on no
// branch (a rebase under way). Empty when there are none.
QString uncommitted(const QString& root, const QString& branch, const QString& worktree) {
    const auto trees = worktree::list(root);
    if (!trees.value)
        return QStringLiteral("couldn't list the worktrees: %1").arg(lastLine(trees.error, QStringLiteral("git worktree list failed")));
    for (const worktree::Info& w : *trees.value) {
        const bool own = w.detached && !worktree.isEmpty() && realPath(w.path) == realPath(worktree);
        if ((w.branch != branch && !own) || !QFileInfo::exists(w.path)) continue;
        const WorktreeStatus st = worktreeStatus(w.path);
        if (!st.ok) return QStringLiteral("couldn't look at %1: %2").arg(w.path, lastLine(st.error, QStringLiteral("git status failed")));
        if (!st.entries.isEmpty())
            return QStringLiteral("%1 has uncommitted changes (%2). Commit or remove them first")
                .arg(w.path, queue::uncommittedList(st.paths()));
    }
    return {};
}

// Git's record of a worktree on `branch` whose folder is gone, dropped, so
// one can be made again.
void forgetGoneWorktree(const QString& root, const QString& branch) {
    const auto trees = worktree::list(root);
    if (!trees.value) return;
    for (const worktree::Info& w : *trees.value)
        if (w.branch == branch && !QFileInfo::exists(w.path)) git(root, {QStringLiteral("worktree"), QStringLiteral("remove"), w.path});
}

// What's wrong with a unit's PR, for its fix, and the worktree to fix it in.
struct FixStart {
    QString error, target, targetCommit, worktree;
    // What the fix builds on: the accepted commit, or the PR's head when
    // that's it with its base (`updatedWith`) merged in (Update branch).
    QString start, updatedWith;
    QStringList files;
    QJsonArray failed;
    bool hasCI = false;
};

// What's wrong: a conflict first, as GitHub runs no checks on a PR with one.
FixStart fixProblem(const QString& root, const QString& sid, const FixableUnit& unit, const queue::Item& item, const QString& def,
                    IntegrationCache& cache) {
    FixStart p;
    const queue::StackReady& rd = unit.rd;
    const QString start = QStringLiteral("Nothing was started: ");
    const QString tip = branchCommit(root, QStringLiteral("refs/heads/") + rd.branch);
    p.start = rd.commit;
    if (!unit.prUrl.isEmpty()) {
        integrationLookUp(root, {true, {unit.prUrl}}, cache);
        const queue::RemotePr pr = knownPr(prKey(root, unit.prUrl), cache);
        QString head;
        {
            const QMutexLocker lock(&cache.mutex);
            head = cache.heads.value(root).heads.value(unit.prBranch);
        }
        const bool ours = pr.open() && !pr.crossRepository && pr.headRefName == unit.prBranch;
        if (ours && onlyBaseMerges(root, rd.commit, head, pr.baseRefName, cache)) {
            p.start = head;
            p.updatedWith = pr.baseRefName;
        } else if (ours && pr.updating) {
            // A fix from the commit before GitHub's merge couldn't be pushed.
            p.error = start + QStringLiteral("GitHub is updating PR #%1's branch. Try again once it has").arg(pr.number);
            return p;
        }
    }
    const bool updated = atUpdate(root, tip, rd.commit, p.start);
    if (!item.fixStarted.isEmpty() && !updated && !rd.commit.isEmpty() && !tip.isEmpty() && tip != rd.commit && ancestor(root, rd.commit, tip)) {
        const int n = countCommits(root, ancestor(root, p.start, tip) ? p.start : rd.commit, tip);
        p.error = start + QStringLiteral("%1 has %2 already. %3 accepts %4")
                              .arg(rd.branch, queue::fixCommitsText(n),
                                   unit.prUrl.isEmpty() ? QStringLiteral("Open PR") : QStringLiteral("Update PR"),
                                   n == 1 ? QStringLiteral("it") : QStringLiteral("them"));
        return p;
    }
    p.error = pinnedHolds(root, rd.branch, rd.commit, rd.commitOf, rd.accepted, updated ? tip : QString());
    p.error.replace(QStringLiteral("Nothing was pushed: "), start);
    if (!p.error.isEmpty()) return p;
    if (const QString left = uncommitted(root, rd.branch, item.worktree); !left.isEmpty()) {
        p.error = start + left;
        return p;
    }
    const FoundConflicts c = findConflicts(root, rd, def, cache);
    const QString why = c.error.isEmpty() ? c.conflicts.error : c.error;
    if (why.isEmpty() && !c.conflicts.files.isEmpty()) {
        p.target = c.onto;
        p.targetCommit = c.conflicts.target;
        p.files = c.conflicts.files;
        if (!unit.prUrl.isEmpty()) {
            const QMutexLocker lock(&cache.mutex);
            p.hasCI = !cache.prs.value(prKey(root, unit.prUrl)).checkList.isEmpty();
        }
        return p;
    }
    if (unit.prUrl.isEmpty()) {
        p.error = start + (why.isEmpty() ? QStringLiteral("%1 has no conflicts with %2, and no pull request yet").arg(sid, c.onto) : why);
        return p;
    }
    const FoundChecks f = findFailedChecks(root, unit, p.start, cache);
    if (!f.error.isEmpty())
        p.error = start + f.error;
    else if (f.failed.isEmpty())
        p.error = start + (why.isEmpty() ? QStringLiteral("PR #%1 has no conflicts with %2, and none of its checks failed")
                                               .arg(queue::prNumber(unit.prUrl))
                                               .arg(c.onto)
                                         : why);
    p.target = f.target.isEmpty() ? def : f.target;
    p.failed = f.failed;
    p.hasCI = true;
    return p;
}

// Where a branch's commit is kept, as text that changes with it. Read
// without git, as it's looked at every couple of seconds.
QByteArray branchMark(const QString& root, const QString& branch) {
    const QDir gdir(QDir(root).filePath(QStringLiteral(".git")));
    for (const QString& name : {QStringLiteral("refs/heads/") + branch, QStringLiteral("reftable/tables.list")}) {
        QFile f(gdir.filePath(name));
        if (f.open(QIODevice::ReadOnly)) return f.readAll();
    }
    return {};  // packed: no commit since
}

}  // namespace

namespace daemonqueue {

int countCommits(const QString& root, const QString& from, const QString& to) {
    return git(root, {QStringLiteral("rev-list"), QStringLiteral("--first-parent"), QStringLiteral("--count"),
                      from + QStringLiteral("..") + to})
        .out.trimmed()
        .toInt();
}

void fixCommits(const QString& root, const queue::IntegrationUnit& u, const QList<queue::Item>& items, const Refs& refs,
                const QString& prHead, queue::IntegrationFacts* f) {
    const queue::Item* newest = nullptr;  // accepted, as queue::integration has it
    for (const QString& id : u.order)
        for (const queue::Item& it : items)
            if (it.id == id && it.state == queue::State::Done && !it.branch.isEmpty()) newest = &it;
    if (!newest || newest->fixStarted.isEmpty() || newest->acceptedCommit.isEmpty()) return;
    const QString tip = refs.commits.value(QStringLiteral("refs/heads/") + newest->branch);
    if (tip.isEmpty() || tip == newest->acceptedCommit || !f->contains(newest->acceptedCommit, tip).value_or(false)) return;
    QString from = newest->acceptedCommit;
    if (f->onlyBaseMerges && f->onlyBaseMerges(from, prHead)) {
        if (f->contains(tip, prHead).value_or(false)) return;  // nothing of the fix's yet
        if (f->contains(prHead, tip).value_or(false)) from = prHead;
    }
    f->fixTip = tip;
    f->fixCommits = countCommits(root, from, tip);
}

QString fixRefusal(const QString& root, const QString& branch, const QString& from, const QString& tip, const QString& worktree) {
    const QString at = branchCommit(root, QStringLiteral("refs/heads/") + branch);
    if (at != tip)
        return QStringLiteral("Nothing was pushed: %1 moved since the card was shown (it was at %2, it's at %3 now). Look at the "
                              "card again.")
            .arg(branch, shortSha(tip), shortSha(at));
    if (!ancestor(root, from, tip))
        return QStringLiteral("Nothing was pushed: %1 (%2) no longer contains the accepted commit %3: it was rewritten. Have the "
                              "fix committed on top of %3 instead.")
            .arg(branch, shortSha(tip), shortSha(from));
    const QString left = uncommitted(root, branch, worktree);
    return left.isEmpty() ? QString() : QStringLiteral("Nothing was pushed: ") + left + QLatin1Char('.');
}

FoundConflicts findConflicts(const QString& root, const queue::StackReady& rd, const QString& def, IntegrationCache& cache) {
    FoundConflicts f;
    const QString qdir = queue::queueDir(root);
    const queue::BaseOwner owner =
        queue::baseOwner(rd.base, queue::loadItems(qdir), [&qdir](const QString& s) { return queue::loadStack(qdir, s); });
    QString asked;
    const queue::PrOnto onto =
        queue::prOnto(rd.base, def, owner, baseFacts(root, rd.branch, rd.base, def, owner, nullptr, &asked));
    f.onto = onto.onto;
    if (f.onto.isEmpty()) f.error = asked.isEmpty() ? onto.waits : asked;
    else f.conflicts = targetConflicts(root, rd.commit, f.onto, cache);
    return f;
}

FoundChecks findFailedChecks(const QString& root, const FixableUnit& unit, const QString& start, IntegrationCache& cache) {
    FoundChecks f;
    const QString commit = unit.rd.commit;
    auto no = [&f](const QString& why) {
        f.error = why;
        return f;
    };
    const queue::RemotePr pr = knownPr(prKey(root, unit.prUrl), cache);
    queue::RemoteHeads heads;
    {
        const QMutexLocker lock(&cache.mutex);
        heads = cache.heads.value(root);
    }
    const QString name = QStringLiteral("PR #%1").arg(queue::prNumber(unit.prUrl));
    if (!pr.ok) return no(QStringLiteral("couldn't ask GitHub about %1: %2").arg(name, pr.error));
    if (!heads.ok) return no(QStringLiteral("couldn't ask origin for %1: %2").arg(unit.prBranch, heads.error));
    if (!pr.open()) return no(QStringLiteral("%1 is %2, not open").arg(name, pr.state.toLower()));
    if (pr.crossRepository || pr.headRefName != unit.prBranch)
        return no(QStringLiteral("%1's head is no longer %2 on origin").arg(name, unit.prBranch));
    // A fix starts from the accepted work, so that must be all there is on
    // the PR: somebody else's commits are never built over, and Update PR
    // refuses to replace them too.
    const QString head = heads.heads.value(unit.prBranch);
    if (head != start) {
        if (!head.isEmpty() && ancestor(root, head, commit))
            return no(QStringLiteral("%1 doesn't have everything accepted yet. Update PR first, and GitHub checks that").arg(name));
        return no(QStringLiteral("origin's %1 is at %2, not at the accepted %3: someone else pushed to it. Look at %4 yourself")
                      .arg(unit.prBranch, shortSha(head), shortSha(commit), name));
    }
    if (pr.headRefOid != start)
        return no(QStringLiteral("GitHub hasn't caught up with the last push to %1. Try again in a moment").arg(name));
    f.checks = pr.checks;
    f.target = pr.baseRefName;
    if (f.checks == QLatin1String("fail")) {
        f.failed = failedChecks(root, pr);
        if (f.failed.isEmpty())
            return no(QStringLiteral("GitHub cancelled %1's checks, and none of them failed. Re-run CI instead").arg(name));
    }
    return f;
}

}  // namespace daemonqueue

// The agent launched with the unit's brief, else an agent in the fix's
// worktree (its conversation resumed, so with other arguments).
QString DaemonServer::queueFixPane(const QString& root, const QString& unit, const queue::Item& item) const {
    if (item.fixStarted.isEmpty()) return {};
    QList<const DaemonSession*> live;
    for (const DaemonSession* s : m_sessions)
        if (!s->exited) live << s;
    std::sort(live.begin(), live.end(), [](const DaemonSession* a, const DaemonSession* b) { return a->createdAtMs < b->createdAtMs; });
    for (const DaemonSession* s : std::as_const(live))
        if (queue::startsFix(s->launchArgv(), unit)) return s->paneId();
    // In the main checkout any agent may be there for something else.
    const QString dir = item.worktree.isEmpty() ? QString() : realPath(item.worktree);
    if (dir.isEmpty() || dir == realPath(root)) return {};
    for (const DaemonSession* s : std::as_const(live)) {
        if (!s->runsAgent() || taskOfWorkerConst(s->paneId())) continue;
        const QString cwd = realPath(s->currentCwd());
        if (cwd == dir || cwd.startsWith(dir + QLatin1Char('/'))) return s->paneId();
    }
    return {};
}

void DaemonServer::queueStartFix(IpcConnection* conn, const QString& root, const QString& sid) {
    if (!queue::isStackId(sid) && !queue::isItemId(sid))
        return conn->reply(qFail(QStringLiteral("queue_start_fix needs a stack id (s…) or an item id (q…)")));
    if (m_queues[root].fixStarting.contains(sid))
        return conn->reply(qFail(QStringLiteral("Nothing was started: a fix of %1 is being started already").arg(sid)));
    m_queues[root].fixStarting.insert(sid);
    QPointer<IpcConnection> c(conn);
    auto finish = [this, c, root, sid](const QJsonObject& o) {
        m_queues[root].fixStarting.remove(sid);
        if (c && !c->closed()) c->reply(o);
    };
    // The unit as the queue has it now, and what's in the way of a fix.
    struct Look {
        FixableUnit unit;
        queue::Item item;  // whose branch the PR's is
        QString error;
    };
    auto look = [this, root, sid](const QString& def) {
        Look l;
        l.unit = fixableUnit(root, sid, def);
        l.error = l.unit.error;
        if (const auto it = queue::loadItem(queue::queueDir(root), l.unit.rd.commitOf)) l.item = *it;
        else if (l.error.isEmpty()) l.error = QStringLiteral("Nothing was started: %1 has no accepted work ready for a PR").arg(sid);
        if (l.error.isEmpty() && m_queues[root].publishes.value(sid).working)
            l.error = QStringLiteral("Nothing was started: %1's pull request is being opened or updated now").arg(sid);
        if (l.error.isEmpty() && m_queues[root].branchUpdating.contains(sid))
            l.error = QStringLiteral("Nothing was started: %1's branch is being updated now").arg(sid);
        return l;
    };
    inBackground(this, [root] { return defaultBranch(root); }, [this, root, sid, look, finish](const QString& def) {
        const Look was = look(def);
        if (!was.error.isEmpty()) return finish(qFail(was.error));
        if (const QString pane = queueFixPane(root, sid, was.item); !pane.isEmpty())
            return finish(qOk({{QStringLiteral("unit"), sid},
                               {QStringLiteral("existing"), true},
                               {QStringLiteral("pane"), pane},
                               {QStringLiteral("worktree"), was.item.worktree},
                               {QStringLiteral("branch"), was.item.branch}}));
        inBackground(
            this,
            [root, sid, def, was, cache = queueIntegrationCache()] {
                FixStart p = fixProblem(root, sid, was.unit, was.item, def, *cache);
                if (!p.error.isEmpty()) return p;
                const QString branch = was.unit.rd.branch, commit = was.unit.rd.commit;
                forgetGoneWorktree(root, branch);
                const auto wt = worktree::ensure(branch, root, worktree::Source::UntrustedBranch);
                if (!wt.value) {
                    p.error = QStringLiteral("Nothing was started: couldn't make a worktree on %1: %2").arg(branch, wt.error);
                    return p;
                }
                p.worktree = *wt.value;
                const QString head = branchCommit(p.worktree, QStringLiteral("HEAD"));
                const QString left = head == commit || atUpdate(root, head, commit, p.start)
                                         ? uncommitted(root, branch, p.worktree)
                                         : QStringLiteral("%1 isn't at the accepted %2").arg(p.worktree, shortSha(commit));
                if (!left.isEmpty()) {
                    p.error = QStringLiteral("Nothing was started: ") + left;
                } else if (head != p.start) {
                    // On top of what's on the PR, so Update PR can push the fix.
                    worktree::Checkout checkout;
                    checkout.root = root;
                    checkout.worktree = p.worktree;
                    checkout.commit = p.start;
                    checkout.existing = true;
                    const auto safe = worktree::safeCheckoutArgs(checkout);
                    QString why = safe.error;
                    if (safe.value) {
                        const Git ff = git(p.worktree, *safe.value + QStringList{QStringLiteral("merge"), QStringLiteral("--quiet"),
                                                                                 QStringLiteral("--ff-only"), p.start});
                        if (!ff.ok) why = lastLine(ff.err, QStringLiteral("git merge failed"));
                    }
                    if (!why.isEmpty())
                        p.error = QStringLiteral("Nothing was started: couldn't fast-forward %1 to origin's: %2").arg(branch, why);
                }
                return p;
            },
            [this, root, sid, def, was, look, finish](const FixStart& p) {
                if (!p.error.isEmpty()) {
                    queueChanged(root);  // the card says what was found
                    return finish(qFail(p.error));
                }
                // Against the queue as it is now.
                Look now = look(def);
                if (!now.error.isEmpty()) return finish(qFail(now.error));
                const queue::StackReady& rd = was.unit.rd;
                if (now.unit.rd.commit != rd.commit || now.unit.rd.commitOf != rd.commitOf || now.unit.prUrl != was.unit.prUrl)
                    return finish(qFail(QStringLiteral("Nothing was started: %1 changed meanwhile. Try again.").arg(sid)));
                now.item.fixStarted = daemonqueue::now();
                now.item.worktree = p.worktree;
                now.item.worktreeNote.clear();  // it said how the accept left the one before
                QString error;
                if (!queue::saveItem(queue::queueDir(root), now.item, &error)) return finish(qFail(error));
                queueWatchFixes(root);
                queueChanged(root);
                queue::FixBrief b;
                b.unit = sid;
                b.title = now.unit.title;
                b.prUrl = now.unit.prUrl;
                b.branch = rd.branch;
                b.commit = p.start;
                b.updatedWith = p.updatedWith;
                b.target = p.target;
                b.targetCommit = p.targetCommit;
                b.files = p.files;
                b.failed = p.failed;
                b.hasCI = p.hasCI;
                b.hasChecks = repoHasChecks(root, m_config);
                const QString brief = queue::fixBrief(b), worker = m_config->queueWorker();
                QJsonObject out{{QStringLiteral("unit"), sid},
                                {QStringLiteral("existing"), false},
                                {QStringLiteral("worktree"), p.worktree},
                                {QStringLiteral("branch"), rd.branch},
                                {QStringLiteral("commit"), p.start},
                                {QStringLiteral("command"), worker},
                                {QStringLiteral("argv"), QJsonArray::fromStringList(queue::agentArgv(worker, brief))},
                                {QStringLiteral("brief"), brief},
                                {QStringLiteral("target_branch"), p.target},
                                {QStringLiteral("problem"), p.files.isEmpty() ? QStringLiteral("checks") : QStringLiteral("conflict")}};
                if (p.files.isEmpty()) {
                    QJsonArray names;
                    for (const QJsonValue& v : p.failed) names << v.toObject().value(QStringLiteral("name"));
                    out[QStringLiteral("failed_checks")] = names;
                } else {
                    out[QStringLiteral("conflict_files")] = QJsonArray::fromStringList(p.files);
                    out[QStringLiteral("target_commit")] = p.targetCommit;
                }
                finish(qOk(out));
            });
    });
}

QString DaemonServer::queueAcceptFix(const QString& root, const QString& id, int commits, const QString& from, const QString& to) {
    const QString qdir = queue::queueDir(root);
    auto it = queue::loadItem(qdir, id);
    if (!it || it->state != queue::State::Done || it->acceptedCommit != from)
        return QStringLiteral("%1 changed while it was being pushed").arg(id);
    queue::acceptFix(*it, to);
    it->fixStarted.clear();  // that fix is over: a later commit there isn't its
    QString error;
    if (!queue::saveItem(qdir, *it, &error)) return error;
    const QString text = queue::fixHistoryText(commits, from, to);
    QJsonArray reviews = readReviews(qdir, id);
    reviews << QJsonObject{{QStringLiteral("verdict"), QString()},
                           {QStringLiteral("label"), QStringLiteral("not reviewed")},
                           {QStringLiteral("text"), text},
                           {QStringLiteral("by"), QStringLiteral("you")},
                           {QStringLiteral("action"), QStringLiteral("fix_accepted")},
                           {QStringLiteral("from"), from},
                           {QStringLiteral("to"), to},
                           {QStringLiteral("at"), now()}};
    writeText(reviewsPath(qdir, id), QString::fromUtf8(QJsonDocument(reviews).toJson(QJsonDocument::Indented)));
    if (m_tasks.contains(it->task))
        logToTask(m_tasks[it->task], QStringLiteral("you"), QString(), QStringLiteral("accepted"), text);
    queueWatchFixes(root);
    queueChanged(root);
    queueTick(root);  // what comes after it starts from the new commit
    return {};
}

QHash<QString, DaemonServer::FixWatch> DaemonServer::queueFixesStarted(const QString& qdir, const QList<queue::Item>& items) {
    QHash<QString, FixWatch> out;
    for (const queue::Item& it : items) {
        if (it.fixStarted.isEmpty() || it.state != queue::State::Done || it.branch.isEmpty()) continue;
        const QString unit = queue::unitIdOf(it, items);
        bool gone = false;
        QString title;
        if (queue::isStackId(unit)) {
            const auto st = queue::loadStack(qdir, unit);
            if (st) title = st->title;
            gone = st && st->dismissed == it.branch;
        } else {
            for (const queue::Item& r : items)
                if (r.id == unit) title = r.title;
            gone = std::any_of(items.cbegin(), items.cend(), [&](const queue::Item& r) {
                return r.id == unit && r.prDismissed == it.branch && r.prDismissedCommit == it.acceptedCommit;
            });
        }
        if (!gone) out.insert(it.branch, {unit, it, {}, {}, title});
    }
    return out;
}

bool DaemonServer::queueKeepFixes(const QString& root, QHash<QString, FixWatch> fixes) {
    if (fixes.isEmpty() && !m_fixes.contains(root)) return false;
    Fixes& kept = m_fixes[root];
    bool moved = false, committed = false;
    for (auto b = fixes.begin(); b != fixes.end(); ++b) {
        b->mark = QString::fromUtf8(branchMark(root, b.key()));
        b->pane = queueFixPane(root, b->unit, b->item);
        if (!b->pane.isEmpty()) pushFix(root, b->unit);  // said only when it's news
        const auto was = kept.branches.constFind(b.key());
        if (was == kept.branches.cend()) continue;
        committed = committed || was->mark != b->mark;
        moved = moved || was->mark != b->mark || was->pane != b->pane;
    }
    // Its pane closed, or that fix is over: its line goes.
    for (auto was = kept.branches.cbegin(); was != kept.branches.cend(); ++was)
        if (!was->pane.isEmpty() && fixes.value(was.key()).pane.isEmpty()) pushFix(root, was->unit);
    kept.branches = fixes;
    agentWorkSoon();
    // Its next step is another one, in the list of every repository too.
    if (committed) queueOverviewLook(root);
    queueFixWatchNext(root);
    return moved;
}

void DaemonServer::queueWatchFixes(const QString& root) {
    const QString qdir = queue::queueDir(root);
    queueKeepFixes(root, queueFixesStarted(qdir, queue::loadItems(qdir)));
}

void DaemonServer::queueFixWatchNext(const QString& root) {
    const auto f = m_fixes.find(root);
    if (f == m_fixes.end() || f->watching || f->branches.isEmpty()) return;
    f->watching = true;
    QTimer::singleShot(kQueueFixWatchMs, this, [this, root] {
        const auto f = m_fixes.find(root);
        if (f == m_fixes.end()) return;
        f->watching = false;
        if (!m_config || !m_config->queueEnabled()) return;
        if (!queueKeepFixes(root, f->branches)) return;
        if (m_queues.contains(root)) queueWatchFixes(root);
        queueChanged(root);
    });
}

}  // namespace cortlandd
