// Merge readiness (docs/queue.md, "Merge readiness"): a stack's or loose
// item's accepted commit combined with the commit its target branch has now.
// Every integration view tries the merge (git merge-tree: no ref, index or
// worktree is touched). When you ask, the combination's checks run in a
// disposable detached worktree of a commit no ref names, under the
// heavy-check permit. What they find is kept for exactly that pair of
// commits. Nothing here moves a branch, pushes or merges; only fetchTarget,
// before a push and for an open PR, fetches the target branch.

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "config.h"
#include "ipcserver.h"
#include "panelaunch.h"
#include "queue.h"
#include "queuecandidate.h"
#include "sandbox.h"
#include "verify.h"
#include "worktrees.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QSaveFile>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <optional>
#include <utility>

namespace cortlandd {

using namespace daemonqueue;

namespace {

// Merge trials kept per daemon, before they're forgotten.
constexpr int kMaxTrials = 512;
// Files in conflict whose commits on each side are looked up, and how many.
constexpr int kMaxExplained = 20;
constexpr int kCommitsPerSide = 3;
// A running command's last line goes to the views at most this often.
constexpr qint64 kLineIntervalMs = 1000;

QString runKey(const QString& root, const QString& unit) { return root + QLatin1Char('\n') + unit; }

QString runsDir(const QString& root) { return QDir(queue::queueDir(root)).filePath(QStringLiteral("candidate-runs")); }

// The last check of each unit, outside the repository: .cortland/queue can
// arrive with a clone or a pull, and a result from there proves nothing.
QString resultsPath(const QString& root) {
    const QString key = QString::fromLatin1(QCryptographicHash::hash(root.toUtf8(), QCryptographicHash::Sha256).toHex().left(32));
    return QDir(QFileInfo(queue::TrustStore::defaultPath()).path())
        .filePath(QStringLiteral("queue-candidates/%1.json").arg(key));
}
QJsonObject loadResults(const QString& root) { return QJsonDocument::fromJson(readText(resultsPath(root)).toUtf8()).object(); }

bool saveResult(const QString& root, const QString& unit, const QJsonObject& result) {
    QJsonObject all = loadResults(root);
    // Those of units that are gone go too.
    const QString qdir = queue::queueDir(root);
    for (const QString& u : all.keys())
        if (!QFileInfo::exists(queue::isStackId(u) ? queue::stackPath(qdir, u) : queue::itemPath(qdir, u))) all.remove(u);
    all.insert(unit, result);
    const QString path = resultsPath(root);
    if (!QDir().mkpath(QFileInfo(path).path())) return false;
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    f.write(QJsonDocument(all).toJson(QJsonDocument::Indented));
    return f.commit();
}

// What of the checks is kept: each one's end, with the output of those that
// didn't pass.
QJsonArray keptChecks(const QJsonArray& checks) {
    QJsonArray out;
    for (const QJsonValue& v : checks) {
        const QJsonObject c = v.toObject();
        QJsonObject o;
        for (const char* k : {"name", "command", "state", "reason", "exit_code", "duration_ms", "tests"})
            if (c.contains(QLatin1String(k))) o[QLatin1String(k)] = c.value(QLatin1String(k));
        if (c.value(QStringLiteral("state")).toString() != QLatin1String("passed"))
            o[QStringLiteral("output_tail")] =
                QString::fromUtf8(c.value(QStringLiteral("output_tail")).toString().toUtf8().right(queue::kAttemptOutputBytes));
        out << o;
    }
    return out;
}

queue::MergeTrial trialFrom(const QJsonObject& o) {
    queue::MergeTrial t;
    t.ok = true;
    t.clean = o.value(QStringLiteral("clean")).toBool();
    t.tree = o.value(QStringLiteral("tree")).toString();
    t.files = o.value(QStringLiteral("files")).toArray();
    return t;
}

// `dir` is one of the queue's candidate worktrees (nothing else is ever
// removed from here).
bool isCandidateDir(const QString& root, const QString& dir) {
    return QFileInfo(QDir::cleanPath(dir)).path() == QDir::cleanPath(runsDir(root)) && !QFileInfo(dir).fileName().isEmpty();
}

// Whether any of the work a unit's accepted commit holds was an agent's in a
// sandbox: its items', and those of everything they were built on.
bool sandboxedWork(const QString& unit, const QList<queue::Item>& items) {
    QStringList todo;
    for (const queue::Item& it : items)
        if (it.state == queue::State::Done && queue::unitIdOf(it, items) == unit) todo << it.id;
    QSet<QString> seen;
    while (!todo.isEmpty()) {
        const QString id = todo.takeLast();
        if (seen.contains(id)) continue;
        seen.insert(id);
        for (const queue::Item& it : items) {
            if (it.id != id) continue;
            if (it.sandbox) return true;
            todo += it.after;
        }
    }
    return seen.isEmpty();  // nothing known of it: in a sandbox
}

}  // namespace

namespace daemonqueue {

void addCandidate(const QString& root, const Refs& refs, const queue::RemoteHeads& heads, qint64 now,
                  const QJsonObject& results, IntegrationCache& cache, QJsonObject& view) {
    // Only for accepted work that's still to be merged, as one whole, and
    // whose PR is the one Cortland knows.
    const QString status = view.value(QStringLiteral("status")).toString();
    const QString next = view.value(QStringLiteral("next_action")).toString();
    const bool wanted = status == QLatin1String("not_published") || status == QLatin1String("published") ||
                        (status == QLatin1String("outstanding") && next == QLatin1String("push_to_pr")) ||
                        (status == QLatin1String("unknown") && next == QLatin1String("refresh"));
    const QJsonObject accepted = view.value(QStringLiteral("accepted")).toObject();
    const QJsonObject pr = view.value(QStringLiteral("pr")).toObject();
    queue::CandidateFacts f;
    f.head = accepted.value(QStringLiteral("commit")).toString();
    if (!wanted || f.head.isEmpty()) return;
    const QString unit = view.value(QStringLiteral("unit")).toString();
    f.branch = accepted.value(QStringLiteral("branch")).toString();
    f.branchTip = refs.commits.value(QStringLiteral("refs/heads/") + f.branch);
    // Fast-forwarded to what Update branch made, for a fix: no work of its own.
    if (atUpdate(root, f.branchTip, f.head, view.value(QStringLiteral("updated_head")).toString())) f.branchTip = f.head;
    // Where it goes: its PR's base, else where Open PR aims.
    f.targetBranch = pr.value(QStringLiteral("base")).toString();
    if (f.targetBranch.isEmpty()) f.targetBranch = view.value(QStringLiteral("base")).toObject().value(QStringLiteral("onto")).toString();
    if (f.targetBranch.isEmpty()) f.targetBranch = view.value(QStringLiteral("target")).toObject().value(QStringLiteral("branch")).toString();

    // That branch's commit: as origin just said, else as git last saw origin,
    // else (no origin has it) this repository's own.
    const QString tracked = refs.commits.value(QStringLiteral("refs/remotes/origin/") + f.targetBranch);
    const QString asked = heads.ok ? heads.heads.value(f.targetBranch) : QString();
    const bool askedNow = heads.ok && now - heads.at <= queue::kIntegrationFreshMs;
    f.target = askedNow ? asked : QString();
    if (f.target.isEmpty()) f.target = tracked;
    if (f.target.isEmpty()) f.target = asked;
    if (f.target.isEmpty()) f.target = refs.commits.value(QStringLiteral("refs/heads/") + f.targetBranch);
    const bool hasOrigin = !tracked.isEmpty() || heads.ok ||
                           git(root, {QStringLiteral("config"), QStringLiteral("--get"), QStringLiteral("remote.origin.url")}).ok;
    f.hasOrigin = hasOrigin;
    // With no origin at all, this repository's branch is the only one.
    const QJsonObject evidence = view.value(QStringLiteral("evidence")).toObject();
    f.fresh = (evidence.value(QStringLiteral("complete")).toBool() &&
               evidence.value(QStringLiteral("age_secs")).toDouble() * 1000 <= queue::kIntegrationFreshMs) ||
              (!hasOrigin && pr.isEmpty());
    f.headOnPr = pr.isEmpty() || status == QLatin1String("published");
    if (!f.target.isEmpty()) {
        f.targetHere = git(root, {QStringLiteral("cat-file"), QStringLiteral("-e"), f.target + QStringLiteral("^{commit}")}).ok;
        if (f.targetHere) f.trial = tryMerge(root, f.head, f.target, cache);
    }
    f.last = results.value(unit).toObject();
    {
        const QMutexLocker lock(&cache.mutex);
        f.running = cache.candidateRuns.value(runKey(root, unit));
    }
    view[QStringLiteral("candidate")] = queue::candidateView(f);
}

QJsonObject candidateResults(const QString& root) { return loadResults(root); }

queue::MergeTrial tryMerge(const QString& root, const QString& head, const QString& target, IntegrationCache& cache) {
    const QString key = root + QLatin1Char('\n') + head + QLatin1Char('\n') + target;
    {
        const QMutexLocker lock(&cache.mutex);
        if (const auto i = cache.trials.constFind(key); i != cache.trials.cend()) return trialFrom(*i);
    }
    const Git g = git(root, {QStringLiteral("merge-tree"), QStringLiteral("--write-tree"), QStringLiteral("--name-only"),
                             QStringLiteral("-z"), QStringLiteral("--messages"), target, head});
    queue::MergeTrial t = queue::mergeTrialFrom(g.out, g.code, g.err);
    if (!t.ok) return t;
    // Who changed each file in conflict, on either side since they parted.
    auto commits = [&](const QString& in, const QString& notIn, const QString& path) {
        const Git log = git(root, {QStringLiteral("log"), QStringLiteral("--format=%h %s"), QStringLiteral("-n"),
                                   QString::number(kCommitsPerSide), in, QStringLiteral("--not"), notIn, QStringLiteral("--"),
                                   QStringLiteral(":(top,literal)") + path});
        QJsonArray out;
        for (const QString& line : log.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) out << line.left(120);
        return out;
    };
    for (qsizetype i = 0; i < t.files.size() && i < kMaxExplained; ++i) {
        QJsonObject f = t.files[i].toObject();
        const QString path = f.value(QStringLiteral("path")).toString();
        f[QStringLiteral("target")] = commits(target, head, path);
        f[QStringLiteral("accepted")] = commits(head, target, path);
        t.files[i] = f;
    }
    const QMutexLocker lock(&cache.mutex);
    if (cache.trials.size() > kMaxTrials) cache.trials.clear();
    cache.trials.insert(key, {{QStringLiteral("clean"), t.clean}, {QStringLiteral("tree"), t.tree}, {QStringLiteral("files"), t.files}});
    return t;
}

QString fetchTarget(const QString& root, const QString& branch, const QString& commit, bool* moved) {
    const QString tracking = QStringLiteral("refs/remotes/origin/") + branch;
    if (branchCommit(root, tracking) == commit) return {};
    const Git f = git(root, {QStringLiteral("fetch"), QStringLiteral("--quiet"), QStringLiteral("--no-tags"),
                             QStringLiteral("--no-recurse-submodules"), QStringLiteral("origin"),
                             QStringLiteral("+refs/heads/%1:%2").arg(branch, tracking)});
    if (moved) *moved = f.ok;
    // Another fetch may have had the ref just then: the commit is what counts.
    if (!branchCommit(root, commit).isEmpty()) return {};
    const QString e = f.err.trimmed().section(QLatin1Char('\n'), -1);
    return QStringLiteral("couldn't fetch origin's %1: %2").arg(branch, e.isEmpty() ? QStringLiteral("git fetch failed") : e);
}

TargetConflicts targetConflicts(const QString& root, const QString& head, const QString& branch, IntegrationCache& cache) {
    TargetConflicts out;
    QString why;
    if (!originHead(root, branch, &out.target, &why)) {
        out.error = QStringLiteral("couldn't ask origin for %1: %2").arg(branch, why);
        return out;
    }
    if (out.target.isEmpty()) return out;  // nothing there to conflict with
    out.error = fetchTarget(root, branch, out.target);
    if (!out.error.isEmpty()) return out;
    {
        const QMutexLocker lock(&cache.mutex);
        if (const auto h = cache.heads.find(root); h != cache.heads.end() && h->ok) h->heads.insert(branch, out.target);
    }
    const queue::MergeTrial t = tryMerge(root, head, out.target, cache);
    // A git that can't try it says nothing either way, as before this check.
    if (!t.ok && !t.tooOld) out.error = QStringLiteral("git couldn't try merging it into %1: %2").arg(branch, t.error);
    for (const QJsonValue& f : t.files) out.files << f.toObject().value(QStringLiteral("path")).toString();
    if (t.ok && !t.clean && out.files.isEmpty()) out.error = QStringLiteral("git says it conflicts with %1, but not where").arg(branch);
    return out;
}

}  // namespace daemonqueue

void DaemonServer::queueCandidateCheck(IpcConnection* conn, const QString& root, const QString& id, bool wait) {
    QPointer<IpcConnection> c(conn);
    struct Plan {
        QString error, unit;
        QJsonObject view;  // its candidate
        bool sandboxed = true;
    };
    inBackground(
        this,
        [root, id, cache = queueIntegrationCache()]() -> Plan {
            Plan p;
            const QList<queue::Item> items = queue::loadItems(queue::queueDir(root));
            p.unit = id;
            if (queue::isItemId(id)) {
                p.unit.clear();
                for (const queue::Item& it : items)
                    if (it.id == id) p.unit = queue::unitIdOf(it, items);
                if (p.unit.isEmpty()) {
                    p.error = QStringLiteral("No queue item %1 in %2").arg(id, root);
                    return p;
                }
            }
            // Origin and the PR are asked first: the pair is as of now.
            const QJsonArray views = integrationViews(root, items, defaultBranch(root), nullptr, *cache, p.unit, true, nullptr);
            if (views.isEmpty()) {
                p.error = QStringLiteral("Nothing was checked: %1 has no accepted work to merge yet").arg(p.unit);
                return p;
            }
            p.view = views.first().toObject().value(QStringLiteral("candidate")).toObject();
            if (p.view.isEmpty())
                p.error = QStringLiteral("Nothing was checked: %1").arg(views.first().toObject().value(QStringLiteral("reason")).toString());
            p.sandboxed = sandboxedWork(p.unit, items);
            return p;
        },
        [this, c, root, wait](const Plan& p) {
            auto reply = [c](const QJsonObject& o) {
                if (c && !c->closed()) c->reply(o);
            };
            if (!p.error.isEmpty()) return reply(qFail(p.error));
            const QString state = p.view.value(QStringLiteral("state")).toString();
            const QString head = p.view.value(QStringLiteral("head")).toString(), target = p.view.value(QStringLiteral("target")).toString();
            QJsonObject res{{QStringLiteral("unit"), p.unit}, {QStringLiteral("candidate"), p.view}};
            if (state == QLatin1String("unknown"))
                return reply(qFail(QStringLiteral("Nothing was checked: %1").arg(p.view.value(QStringLiteral("reason")).toString())));
            // A conflict has no combination to check; one that passed stands.
            if (state == QLatin1String("conflict") || state == QLatin1String("ready") || state == QLatin1String("passed")) {
                queueCandidateCancel(root, p.unit, QStringLiteral("what it was checking changed"));
                queueChanged(root);
                res[QStringLiteral("started")] = false;
                return reply(qOk(res));
            }
            const auto going = m_queues[root].candidates.constFind(p.unit);
            const bool same = going != m_queues[root].candidates.cend() && going->head == head && going->target == target;
            if (!same) {
                queueCandidateCancel(root, p.unit, QStringLiteral("a check of newer commits replaced it"));
                queueCandidateStart(root, p.unit, head, target, p.view.value(QStringLiteral("target_branch")).toString(), p.sandboxed);
            }
            if (wait) {
                m_queues[root].candidates[p.unit].waiters << reply;
                return;
            }
            res[QStringLiteral("started")] = !same;
            reply(qOk(res));
        });
}

void DaemonServer::queueCandidateStart(const QString& root, const QString& unit, const QString& head, const QString& target,
                                       const QString& targetBranch, bool sandboxed) {
    const QString dir = QDir(runsDir(root)).filePath(unit + QLatin1Char('-') + QUuid::createUuid().toString(QUuid::Id128).left(12));
    QueueRunner::Candidate& run = m_queues[root].candidates[unit];
    run = QueueRunner::Candidate{};
    run.dir = dir;
    run.head = head;
    run.target = target;
    queueCandidateState(root, unit, QStringLiteral("checking"));
    qInfo("queue %s: %s's accepted %s is checked with %s at %s in %s", qPrintable(root), qPrintable(unit),
          qPrintable(head.left(12)), qPrintable(targetBranch), qPrintable(target.left(12)), qPrintable(dir));
    // Its result, for exactly these commits: kept, and said to whoever waits.
    auto finish = [this, root, unit, dir, head, target, targetBranch](const QString& commit, const QJsonObject& resp) {
        QueueRunner& q = m_queues[root];
        if (q.candidates.value(unit).dir != dir) return;  // cancelled: nothing it found counts
        const QueueRunner::Candidate run = q.candidates.take(unit);
        queueCandidateState(root, unit, {});
        QString why;
        const QString outcome = queue::candidateOutcome(commit, resp, &why);
        if (m_shuttingDown || m_handedOver) {
            // Stopped by close() or an upgrade, so it says nothing about the commits: no
            // result. Its checkout is left to the next start's sweep, as a
            // removal begun now could be cut off half-way.
            qInfo("queue %s: %s's merge check stopped: %s", qPrintable(root), qPrintable(unit), qPrintable(why));
            for (const auto& w : run.waiters) w(qFail(QStringLiteral("%1's merge check was stopped: %2").arg(unit, why)));
            return;
        }
        queueCandidateRemove(root, dir);
        QJsonObject kept{{QStringLiteral("head"), head},
                         {QStringLiteral("target"), target},
                         {QStringLiteral("target_branch"), targetBranch},
                         {QStringLiteral("commit"), commit},
                         {QStringLiteral("outcome"), outcome},
                         {QStringLiteral("at"), now()}};
        if (!why.isEmpty()) kept[QStringLiteral("why")] = why;
        const QJsonObject result = resp.value(QStringLiteral("result")).toObject();
        if (result.contains(QStringLiteral("checks")))
            kept[QStringLiteral("checks")] = keptChecks(result.value(QStringLiteral("checks")).toArray());
        if (result.contains(QStringLiteral("evidence"))) kept[QStringLiteral("evidence")] = result.value(QStringLiteral("evidence"));
        const bool saved = saveResult(root, unit, kept);
        if (!saved) qWarning("queue %s: %s's merge check couldn't be kept", qPrintable(root), qPrintable(unit));
        qInfo("queue %s: %s's merge check: %s%s%s", qPrintable(root), qPrintable(unit), qPrintable(outcome),
              why.isEmpty() ? "" : ": ", qPrintable(why));
        // The checks may have taken longer than origin's answer stays fresh:
        // asked again, so the view says whether its branch moved meanwhile.
        IntegrationLookups again{true, {}};
        const QString qdir = queue::queueDir(root);
        if (queue::isStackId(unit)) {
            if (const auto st = queue::loadStack(qdir, unit); st && !st->prUrl.isEmpty()) again.prUrls << st->prUrl;
        } else if (const auto it = queue::loadItem(qdir, unit); it && !it->prUrl.isEmpty()) {
            again.prUrls << it->prUrl;
        }
        queueIntegrationLookUp(root, again);
        queueChanged(root);
        QJsonObject said = kept;
        said[QStringLiteral("unit")] = unit;
        for (const auto& w : run.waiters)
            w(saved ? qOk(said) : qFail(QStringLiteral("%1's merge check ended (%2), but its result couldn't be saved").arg(unit, outcome)));
    };
    struct Made {
        QString error, commit;
    };
    inBackground(
        this,
        [root, dir, head, target, targetBranch, cache = queueIntegrationCache()]() -> Made {
            const queue::MergeTrial t = tryMerge(root, head, target, *cache);
            if (!t.ok) return {QStringLiteral("git couldn't merge them: %1").arg(t.error), {}};
            if (!t.clean) return {QStringLiteral("they conflict"), {}};
            // The combination as a merge would make it, on no branch. It's
            // Cortland's, never the person's, and goes with the checkout.
            const Git commit = git(root, {QStringLiteral("-c"), QStringLiteral("user.name=Cortland"), QStringLiteral("-c"),
                                          QStringLiteral("user.email=cortland@localhost"), QStringLiteral("commit-tree"), t.tree,
                                          QStringLiteral("-p"), target, QStringLiteral("-p"), head, QStringLiteral("-m"),
                                          QStringLiteral("Cortland: %1 combined with %2, for its checks only").arg(head.left(12), targetBranch)});
            if (!commit.ok) return {QStringLiteral("git commit-tree failed: %1").arg(commit.err.trimmed().left(500)), {}};
            const QString made = commit.out.trimmed();
            if (!QDir().mkpath(QFileInfo(dir).path())) return {QStringLiteral("couldn't make %1").arg(QFileInfo(dir).path()), {}};
            worktree::Checkout checkout;
            checkout.root = root;
            checkout.worktree = dir;
            checkout.commit = made;
            const auto safe = worktree::safeCheckoutArgs(checkout);
            if (!safe.value) return {safe.error, {}};
            const Git add = git(root,
                                *safe.value +
                                    QStringList{QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("--detach"),
                                                QStringLiteral("--quiet"), dir, made},
                                300000);
            if (!add.ok) return {QStringLiteral("git worktree add failed: %1").arg(add.err.trimmed().left(500)), {}};
            return {{}, made};
        },
        [this, root, unit, dir, sandboxed, finish](const Made& made) {
            if (m_queues[root].candidates.value(unit).dir != dir) {
                queueCandidateRemove(root, dir);  // cancelled while it was made
                return;
            }
            if (!made.error.isEmpty())
                return finish({}, qFail(QStringLiteral("the combination couldn't be set up: %1").arg(made.error)));
            GateCall call;
            call.paneless = true;
            call.item = unit;
            call.queueRoot = root;
            call.alive = [this, root, unit, dir] { return m_queues[root].candidates.value(unit).dir == dir; };
            call.launch = [this, root, unit, dir, sandboxed](std::function<void(const QJsonObject&)> answer) {
                if (auto run = m_queues[root].candidates.find(unit); run != m_queues[root].candidates.end() && run->dir == dir) {
                    run->started = now();
                    run->step.clear();
                    run->stepIndex = run->steps = 0;
                    run->line.clear();
                    run->throttle = std::make_shared<verify::LineThrottle>(kLineIntervalMs);
                }
                queueCandidateState(root, unit, QStringLiteral("checking"));
                QStringList args;
                if (sandboxed) {
                    // An agent's work, as its own checks ran: in a sandbox
                    // whose workspace is this checkout alone.
                    panelaunch::Request req;
                    req.argv = {QStringLiteral("true")};  // checks put their own command here
                    req.startDirectory = dir;
                    req.baseEnv = m_windowEnv;
                    req.sandboxed = true;
                    req.sandboxConfine.insert(QStringLiteral("root"), dir);
                    panelaunch::Spec spec = panelaunch::buildSpec(panelaunch::configFields(m_config), req);
                    spec.sandboxClaudeState = false;
                    const panelaunch::Result built = panelaunch::prepare(spec);
                    args = built.sandboxArgs;
                    const qsizetype end = args.indexOf(QStringLiteral("--"));
                    if (!built.ok || end < 0 || built.sandboxRoot != QFileInfo(dir).canonicalFilePath())
                        return answer(qFail(QStringLiteral("its checks need a sandbox, and one couldn't be made: %1")
                                                .arg(built.error.isEmpty() ? QStringLiteral("its checkout can't be a workspace")
                                                                           : built.error)));
                    // The repository's git data only read: no check can move
                    // a branch, or touch another worktree's.
                    const QString common = built.sandboxGitCommonDir;
                    const QStringList binds{QStringLiteral("--ro-bind"), common, common};
                    if (!common.isEmpty())
                        for (qsizetype i = 0; i < binds.size(); ++i) args.insert(end + i, binds[i]);
                }
                initChecks();
                // Each command as it starts: the record says which, for the
                // card and drawer.
                auto step = [this, root, unit, dir](const QString& name, int index, int count) {
                    const auto run = m_queues[root].candidates.find(unit);
                    if (run == m_queues[root].candidates.end() || run->dir != dir) return;
                    run->step = name;
                    run->stepIndex = index;
                    run->steps = count;
                    // A new command: no line of its own yet, and its first is sent at once.
                    run->line.clear();
                    if (run->throttle) run->throttle->reset();
                    queueCandidateState(root, unit, QStringLiteral("checking"));
                };
                m_verify->runCandidate(dir, args, [answer](const QVariantMap& r) {
                    if (!r.value(QStringLiteral("ok")).toBool()) return answer(qFail(r.value(QStringLiteral("error")).toString()));
                    answer(qOk(verify::baselineJson(r)));
                }, step, [this, root, unit, dir] { queueCandidatePrinted(root, unit, dir); });
            };
            call.done = [finish, commit = made.commit](const QJsonObject& resp, qint64) { finish(commit, resp); };
            gateEnter(call, dir, unit + QStringLiteral(" (merge check)"), false,
                      [this, root, unit](bool granted, const QString& reason) {
                          if (!granted) queueCandidateState(root, unit, QStringLiteral("waiting"), reason);
                      });
        });
}

void DaemonServer::queueCandidateState(const QString& root, const QString& unit, const QString& state, const QString& reason) {
    const auto run = m_queues[root].candidates.constFind(unit);
    const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
    {
        const QMutexLocker lock(&cache->mutex);
        if (state.isEmpty() || run == m_queues[root].candidates.cend()) {
            cache->candidateRuns.remove(runKey(root, unit));
        } else {
            QJsonObject o{{QStringLiteral("head"), run->head}, {QStringLiteral("target"), run->target}, {QStringLiteral("state"), state}};
            if (!reason.isEmpty()) o[QStringLiteral("reason")] = reason;
            if (state == QLatin1String("checking") && !run->started.isEmpty()) {
                o[QStringLiteral("started")] = run->started;
                if (run->steps > 0) {
                    o[QStringLiteral("step")] = run->step;
                    o[QStringLiteral("step_index")] = run->stepIndex;
                    o[QStringLiteral("steps")] = run->steps;
                    if (!run->line.isEmpty()) o[QStringLiteral("line")] = run->line;
                }
            }
            cache->candidateRuns.insert(runKey(root, unit), o);
        }
    }
    queueChanged(root);
}

void DaemonServer::queueCandidatePrinted(const QString& root, const QString& unit, const QString& dir) {
    const auto run = m_queues[root].candidates.find(unit);
    if (run == m_queues[root].candidates.end() || run->dir != dir || !run->throttle) return;
    const qint64 at = QDateTime::currentMSecsSinceEpoch();
    switch (run->throttle->arrived(at)) {
    case verify::LineThrottle::Now: return queueCandidateLine(root, unit);
    case verify::LineThrottle::Later:
        QTimer::singleShot(run->throttle->waitMs(at), Qt::PreciseTimer, this,
                           [this, root, unit, dir] { queueCandidateLineDue(root, unit, dir); });
        return;
    case verify::LineThrottle::Nothing: return;
    }
}

void DaemonServer::queueCandidateLineDue(const QString& root, const QString& unit, const QString& dir) {
    const auto run = m_queues[root].candidates.find(unit);
    if (run == m_queues[root].candidates.end() || run->dir != dir || !run->throttle) return;
    const qint64 at = QDateTime::currentMSecsSinceEpoch();
    if (run->throttle->due(at)) return queueCandidateLine(root, unit);
    // Woken early, the look still owed: again when it's due.
    if (run->throttle->pending())
        QTimer::singleShot(std::max<qint64>(1, run->throttle->waitMs(at)), Qt::PreciseTimer, this,
                           [this, root, unit, dir] { queueCandidateLineDue(root, unit, dir); });
}

void DaemonServer::queueCandidateLine(const QString& root, const QString& unit) {
    const auto run = m_queues[root].candidates.find(unit);
    if (run == m_queues[root].candidates.end() || !m_verify || run->steps <= 0) return;
    const QString line = m_verify->candidateLine(run->dir);
    if (line.isEmpty() || line == run->line) return;
    run->line = line;
    {
        // In the record, for whoever asks next; the views now hear only this.
        const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
        const QMutexLocker lock(&cache->mutex);
        auto rec = cache->candidateRuns.find(runKey(root, unit));
        if (rec != cache->candidateRuns.end()) rec.value()[QStringLiteral("line")] = line;
    }
    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("queue_merge_line")},
                    {QStringLiteral("root"), root},
                    {QStringLiteral("unit"), unit},
                    {QStringLiteral("head"), run->head},
                    {QStringLiteral("step_index"), run->stepIndex},
                    {QStringLiteral("line"), line}});
}

QJsonObject DaemonServer::queueCandidateOutput(const QString& root, const QString& unit) const {
    QJsonObject out{{QStringLiteral("unit"), unit}, {QStringLiteral("running"), false}};
    const auto q = m_queues.constFind(root);
    if (q == m_queues.cend()) return out;
    const auto run = q->candidates.constFind(unit);
    if (run == q->candidates.cend() || run->steps <= 0 || !m_verify) return out;
    bool cut = false;
    out[QStringLiteral("running")] = true;
    out[QStringLiteral("head")] = run->head;
    out[QStringLiteral("step")] = run->step;
    out[QStringLiteral("step_index")] = run->stepIndex;
    out[QStringLiteral("steps")] = run->steps;
    out[QStringLiteral("line")] = run->line;
    out[QStringLiteral("output")] = m_verify->candidateOutput(run->dir, &cut);
    out[QStringLiteral("cut")] = cut;
    return out;
}

bool DaemonServer::queueCandidateCancel(const QString& root, const QString& unit, const QString& why) {
    QueueRunner& q = m_queues[root];
    if (!q.candidates.contains(unit)) return false;
    const QueueRunner::Candidate run = q.candidates.take(unit);
    queueCandidateState(root, unit, {});
    qInfo("queue %s: %s's merge check stopped: %s", qPrintable(root), qPrintable(unit), qPrintable(why));
    gateCancelItem(root, unit);  // waiting for its permit: out of the line
    if (m_verify) m_verify->stopBaseline(run.dir, why);
    // After what it ran has had a moment to go.
    QTimer::singleShot(500, this, [this, root, dir = run.dir] { queueCandidateRemove(root, dir); });
    for (const auto& w : run.waiters) w(qFail(QStringLiteral("%1's merge check was stopped: %2").arg(unit, why)));
    return true;
}

void DaemonServer::queueCandidateItemMoved(const QString& root, const queue::Item& item) {
    const QueueRunner& q = m_queues[root];
    if (q.candidates.isEmpty()) return;
    const QString unit = queue::unitIdOf(item, queue::loadItems(queue::queueDir(root)));
    queueCandidateCancel(root, unit, QStringLiteral("what's accepted changed"));
}

QHash<QString, QString> DaemonServer::queueCandidateRuns(const QString& root) const {
    QHash<QString, QString> out;
    if (const auto q = m_queues.constFind(root); q != m_queues.cend())
        for (auto it = q->candidates.cbegin(); it != q->candidates.cend(); ++it) out.insert(it.key(), it->dir);
    return out;
}

void DaemonServer::queueCandidateViewed(const QString& root, const QHash<QString, QString>& before, const QJsonObject& view) {
    const QString unit = view.value(QStringLiteral("unit")).toString();
    const auto run = m_queues[root].candidates.constFind(unit);
    // One started since the view was asked for is for newer commits than it knows.
    if (run == m_queues[root].candidates.cend() || before.value(unit) != run->dir) return;
    const QJsonObject c = view.value(QStringLiteral("candidate")).toObject();
    const QString head = c.value(QStringLiteral("head")).toString(), target = c.value(QStringLiteral("target")).toString();
    if (head == run->head && target == run->target) return;
    queueCandidateCancel(root, unit,
                         c.isEmpty() ? QStringLiteral("its work isn't all accepted, or is merged already")
                         : head != run->head
                             ? QStringLiteral("the accepted commit changed from %1 to %2").arg(run->head.left(7), head.left(7))
                             : QStringLiteral("%1 moved from %2 to %3")
                                   .arg(c.value(QStringLiteral("target_branch")).toString(), run->target.left(7), target.left(7)));
}

void DaemonServer::queueCandidateRemove(const QString& root, const QString& dir) {
    if (!isCandidateDir(root, dir)) return;
    inBackground(this, [root, dir] { return removeDisposable(root, dir); }, [root, dir](const QString& note) {
        if (!note.isEmpty())
            qWarning("queue %s: merge check's worktree %s: %s", qPrintable(root), qPrintable(dir), qPrintable(note));
    });
}

void DaemonServer::queueCandidateSweep(const QString& root) {
    QSet<QString> mine;
    for (const QueueRunner::Candidate& run : std::as_const(m_queues[root].candidates)) mine.insert(QFileInfo(run.dir).fileName());
    const QDir runs(runsDir(root));
    for (const QString& name : runs.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden))
        if (!mine.contains(name)) queueCandidateRemove(root, runs.filePath(name));
}

}  // namespace cortlandd
