// Private to tools/daemon/daemonqueue*.cpp: the helpers the queue's runner,
// requests and reviewer share (git and gh off the event loop, the item's
// report files, the reviewer's snapshot). Defined in daemonqueue.cpp; not
// part of daemonserver.h, and nothing else but the daemon's tests includes it.
#pragma once

#include "gitservice.h"
#include "queue.h"
#include "queuecandidate.h"
#include "queuetimeline.h"
#include "queuererun.h"
#include "taskboard.h"

#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <optional>
#include <type_traits>
#include <utility>

class Config;

namespace cortlandd {
namespace daemonqueue {

extern const QString kLeadPrefix;

QJsonObject qOk(const QJsonObject& result = {});
QJsonObject qFail(const QString& error);
QString now(bool ms = false);

template <typename Work, typename Done>
void inBackground(QObject* owner, Work work, Done done) {
    using T = std::invoke_result_t<Work>;
    auto* watcher = new QFutureWatcher<T>(owner);
    QObject::connect(watcher, &QFutureWatcher<T>::finished, owner, [watcher, done = std::move(done)]() mutable {
        T result = watcher->result();
        watcher->deleteLater();
        done(result);
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

// git, off the event loop only.
struct Git {
    bool ok = false;
    QString out;
    QString err;
    int code = -1;  // its exit code (-1: it didn't run, crashed or timed out)
};
// Whether git may fetch what a partial clone doesn't have. Never: it fails
// instead (git 2.45 or later; an older one fetches).
enum class Fetch { WhenMissing, Never };
// Timed out: killed, and `err` says after how long.
Git git(const QString& dir, const QStringList& args, int timeoutMs = 60000, Fetch fetch = Fetch::WhenMissing);
// The first `maxBytes` of what git prints, as bytes: past that, git is
// stopped and `cut` set, so output of any size isn't held in memory.
struct GitHead {
    bool ok = false;
    QByteArray out;
    QString err;
};
GitHead gitHead(const QString& dir, const QStringList& args, qsizetype maxBytes, bool* cut, int timeoutMs = 60000,
                Fetch fetch = Fetch::WhenMissing);
// Open PR's and Update PR's pushes: a pre-push hook can run a test suite, so
// they get as long as the Git panel's push does. A cortlandd that quits or
// hands off meanwhile stays running until the push ends (~QCoreApplication
// waits for the thread pool): git is left to finish, never killed mid-push.
constexpr int kGitPushTimeoutMs = git::kUserOperationTimeoutMs;
// `keepBytes`: only the last so many (or up to twice that) of a long output.
Git gh(const QString& dir, const QStringList& args, int timeoutMs = 60000, qsizetype keepBytes = 0);

QString mainRoot(const QString& dir);
bool branchExists(const QString& root, const QString& branch);
QString defaultBranch(const QString& root);
bool merged(const QString& root, const QString& branch, const QString& into);
int behindExisting(const QString& root, const QString& branch, const QString& into);

// The local branches and origin's copies of them, from one git run (loadRefs).
struct Refs {
    QSet<QString> names;  // full ref names: refs/heads/…, refs/remotes/origin/…
    QHash<QString, QString> commits;  // each one's commit
    bool local(const QString& branch) const {
        return !branch.isEmpty() && names.contains(QStringLiteral("refs/heads/") + branch);
    }
    bool onOrigin(const QString& branch) const {
        return !branch.isEmpty() && names.contains(QStringLiteral("refs/remotes/origin/") + branch);
    }
};
Refs loadRefs(const QString& root);

// What git says about a ready card's base (queue::prOnto): from `refs`
// (git's record of origin, for queue_list), or, without them, origin itself
// (git ls-remote, for Open PR); `error` set when origin can't be asked.
queue::BaseFacts baseFacts(const QString& root, const QString& branch, const QString& base, const QString& def, const queue::BaseOwner& owner,
                           const Refs* refs, QString* error = nullptr);

QString shortDiff(const QString& root, const QString& base, const QString& branch);
QString readText(const QString& path);
bool writeText(const QString& path, const QString& text);
QJsonObject itemWithGit(const QString& root, const queue::Item& it, const QString& def, bool body,
                        const Refs* refs = nullptr, bool withGit = true);
QStringList gitIdentityEnv(const QString& root);
QString trustItemWorktree(const QString& root, const QString& branch, const QString& worktree);
bool repoHasChecks(const QString& root, const Config* config);
bool cliInstalled(const QString& program);

QString reviewsPath(const QString& qdir, const QString& id);
QJsonArray readReviews(const QString& qdir, const QString& id);
QString answersPath(const QString& qdir, const QString& id);
// Send back's feedback that couldn't reach a worker, kept for the next try:
// reports/<id>.unsent.txt (docs/queue.md, "Send back").
QString unsentFeedbackPath(const QString& qdir, const QString& id);
QJsonArray readAnswers(const QString& qdir, const QString& id);
void appendAnswer(const QString& qdir, const QString& id, const QJsonObject& entry);

// The worktree's changed and untracked files, as git status lists them
// (worktreeStatus).
struct WorktreeStatus {
    bool ok = false;
    QString error;
    QList<std::pair<QString, QString>> entries;  // "XY" status → path
    // Not in `entries`: files that use a git filter that's off where a
    // sandboxed agent works, so that whether they changed can't be told.
    QStringList unsure;
    QStringList paths() const {
        QStringList out;
        for (const auto& e : entries) out << e.second;
        return out;
    }
};
// `renamesAsBoth`: a renamed file as its old path and its new one.
WorktreeStatus worktreeStatus(const QString& worktree, bool renamesAsBoth = false);

// What checks_explain needs from git and the queue's files (queueexplain.h),
// off the event loop: the facts (head, worktree, dirty, upstream, builds_on)
// plus "_last" (the last attempt) and "_attempts" (how many), which the
// reply's main-thread step takes out before it explains. Empty when the item
// has nothing to explain (never checked, not checking). `git`: look at the
// branch, worktree and base (items in review); else the attempt alone.
QJsonObject checksFacts(const QString& root, const QString& qdir, const queue::Item& it, const QString& def,
                        const QList<queue::Item>& items, bool git);

QString draftPath(const QString& qdir, const QString& id);
QString draftDir(const QString& qdir, const QString& id);
QJsonObject readDraft(const QString& qdir, const QString& id);
void writeDraft(const QString& qdir, const QString& id, const QJsonObject& draft);
bool draftIsIn(const QJsonObject& d);

// What a reviewer must leave as it was (snapTree).
struct TreeSnap {
    QString head;
    QString tree;
    QJsonObject files;  // path → "XY <sha1 of its content>" (and "(HEAD)" → where it points)
};
QString reviewStatePath(const QString& qdir, const QString& id);
TreeSnap snapTree(const QString& root, const QString& worktree, const QString& branch);

// The tests a change weakens, `base` to `head` (docs/queue.md, "Weakened
// tests"), with risk::scan's rules. `note`: why not all of it was scanned.
struct WeakenedScan {
    QString base, head;
    QStringList found;
    QString note;
};
WeakenedScan scanWeakened(const QString& root, const QString& base, const QString& head);

QString checksResult(const QString& qdir, const queue::Item& it);
QString checksSummary(const QString& qdir, const queue::Item& it);
taskboard::Worker* latestReviewer(taskboard::Task& t);

QString sandboxAllowError(const queue::Item& item);

// git's (or gh's) last line, else `fallback`; and a commit in short.
QString lastLine(const QString& err, const QString& fallback);
QString shortSha(const QString& sha);
// What a PR publishes is the accepted commit (`commit`, of item `of`), never
// the branch as it is later (daemonqueue_rpc.cpp): why it doesn't hold any
// more, empty when it does. missingAccepted: only whether every other
// accepted phase and fix is in it. `updated`: a tip that's fine too, as it
// only has the PR's base merged in (atUpdate).
QString pinnedHolds(const QString& root, const QString& branch, const QString& commit, const QString& of,
                    const QHash<QString, QString>& accepted, const QString& updated = {});
QString missingAccepted(const QString& root, const QString& branch, const QString& commit, const QString& of,
                        const QHash<QString, QString>& accepted);
QString heldText(const QString& sid, const queue::StackReady& rd);
// A unit as the queue's files have it, for Fix with an agent: what it
// publishes, or why nothing can be fixed for it.
struct FixableUnit {
    QString error, title;
    QString prUrl, prBranch;
    queue::StackReady rd;
};
FixableUnit fixableUnit(const QString& root, const QString& sid, const QString& def);

// ---- Reading an item remotely (daemonqueue_read.cpp) ----

// queue_item_diff's and queue_evidence_read's whole replies, off the event
// loop. `path`: only that file's patch.
QJsonObject itemDiff(const QString& root, const QString& id, const std::optional<QString>& path);
QJsonObject evidenceRead(const QString& root, const QString& id, const QString& name);

// ---- Integration (daemonqueue_integration.cpp; docs/queue.md, "Integration") ----

// What origin and GitHub last said, per repository, shared by every
// queue_list and queue_show and the lookups behind them (any thread).
struct IntegrationCache {
    QMutex mutex;
    QHash<QString, queue::RemoteHeads> heads;  // root → origin's heads
    QHash<QString, queue::RemotePr> prs;       // root + '\n' + PR URL → the PR
    QSet<QString> inFlight;                    // lookups started and not finished, by the keys above
    QHash<QString, bool> ancestry;             // root + '\n' + a + '\n' + b → a is in b
    QHash<QString, QStringList> changed;       // root + '\n' + a + '\n' + b → the files b changed since it left a
    // Merge readiness (daemoncandidate.cpp): what merging two commits came
    // to, root + '\n' + accepted + '\n' + target → {clean, tree, files}; and
    // the checks of a combination under way, root + '\n' + unit → {head,
    // target, state, reason?}.
    QHash<QString, QJsonObject> trials;
    QHash<QString, QJsonObject> candidateRuns;
    // Open PRs (daemonqueue_pr.cpp): when one in this repository was last
    // seen to have merged, by root: whatever was known before that of origin
    // and the other open PRs is asked again.
    QHash<QString, qint64> prMergedAt;
    // Checks GitHub stopped (daemonqueue_rerun.cpp): why, by the check's URL,
    // each job asked about once. Its own lock is held while one is asked.
    QMutex stopReasonMutex;
    QHash<QString, queue::StopReason> stopReasons;
    // What came of Re-run CI: prKey → each job, by its check's URL.
    QHash<QString, QHash<QString, queue::Rerun>> reruns;
    // What came of Update branch: prKey → the last one.
    QHash<QString, queue::BranchUpdate> branchUpdates;
    double prPace = 1;  // of every wait between two lookups (tests: less, or 0: no rounds)
};
// A PR's key in IntegrationCache::prs and inFlight.
QString prKey(const QString& root, const QString& url);
// Background lookups share two threads, whatever the number of repositories.
QThreadPool* lookupPool();
// At most this many PRs asked about in one round of lookups.
constexpr int kMaxPrLookups = 8;
// Off the event loop: origin's `branch` fetched, unless git's record of it
// (refs/remotes/origin/…) is at `commit` already. Why that commit still isn't
// here; empty when it is. `moved`: it was fetched.
QString fetchTarget(const QString& root, const QString& branch, const QString& commit, bool* moved = nullptr);
// Off the event loop, one round of watching a repository's open PRs
// (docs/queue.md, "While a PR is open"): those due are asked about, or every
// one whose answer is older than `olderThanMs` (from 0 up), with origin's
// heads; a target branch that moved is fetched, so what conflicts with it now
// shows. A PR that merged has the others asked about again at once.
struct PrRound {
    bool changed = false;
    qint64 nextMs = 0;  // when the next one is due (0: no open PR, so never)
    QString def;
    // Units whose accepted work is all merged by such a PR → its commit.
    QHash<QString, QString> merged;
};
PrRound prRound(const QString& root, qint64 olderThanMs, IntegrationCache& cache);
// What a queue_list or queue_show should look up next: origin's heads, and
// these PRs (those stale, missing or offline, not already being looked up).
struct IntegrationLookups {
    bool heads = false;
    QStringList prUrls;
    bool empty() const { return !heads && prUrls.isEmpty(); }
};
// Off the event loop: the integration views of `only` (a unit id), else of
// every stack and every loose item done or with a PR, from what `cache`
// knows, each looked up first with `refresh` (this thread waits; bounded).
// `next`: what to look up in the background, for an answer that isn't fresh.
// `refs`: git's refs as the request loaded them (else loaded here).
QJsonArray integrationViews(const QString& root, const QList<queue::Item>& items, const QString& def, const Refs* refs,
                            IntegrationCache& cache, const QString& only, bool refresh, IntegrationLookups* next);
// Off the event loop: a view's `candidate` (queuecandidate.h): whether its
// accepted commit merges into its target as both are now, and what their
// checks together said (`results`: candidateResults). Left out for work that
// isn't all accepted, is merged, or whose PR needs sorting out first.
void addCandidate(const QString& root, const Refs& refs, const queue::RemoteHeads& heads, qint64 now, const QJsonObject& results,
                  IntegrationCache& cache, QJsonObject& view);
QJsonObject candidateResults(const QString& root);
// Off the event loop: whether `head` conflicts with origin's `branch` as
// origin has it now (docs/queue.md, "Before a PR is pushed"). Asks origin,
// fetches that one branch if its commit isn't here, and tries the merge on
// paper: no branch, index or worktree is touched. What it found is what the
// integration view goes by from then on.
struct TargetConflicts {
    QString error;      // why it can't be told
    QString target;     // origin's commit of it (empty: origin has no such branch)
    QStringList files;  // in conflict (none: it merges)
};
TargetConflicts targetConflicts(const QString& root, const QString& head, const QString& branch, IntegrationCache& cache);
// Off the event loop: merges `head` into `target` on paper. The answer is for
// two commits, so it's kept; one git couldn't give isn't.
queue::MergeTrial tryMerge(const QString& root, const QString& head, const QString& target, IntegrationCache& cache);

// ---- Update branch (daemonqueue_update.cpp; docs/queue.md, "Update branch") ----
// All off the event loop.

// Whether commit `to` is `from` with nothing on top but merges of `base`:
// going down first parents from `to` to `from`, each commit has two parents,
// the second in origin's `base`, and exactly the tree git's own merge of the
// two gives. So nobody changed anything by hand, whoever clicked. False, and
// not remembered, when git can't tell.
bool onlyBaseMerges(const QString& root, const QString& from, const QString& to, const QString& base, IntegrationCache& cache);
// Whether the PR's head is the accepted commit, or that with only its base
// merged in, and origin's branch is there too.
bool isCurrent(const QString& root, const queue::RemotePr& pr, const QString& accepted, IntegrationCache& cache);
// Whether `tip` is `updated` (the accepted commit with only its base merged
// in: onlyBaseMerges), or one of the merges on the way there.
bool atUpdate(const QString& root, const QString& tip, const QString& accepted, const QString& updated);
// Fetches the PR's branch and its base when their commits, by GitHub's answer
// and origin's (`heads`), aren't here, so a merge GitHub made can be told
// from someone's commits. Not for a PR from a fork. True when one was fetched.
bool fetchPrBranches(const QString& root, const queue::RemotePr& pr, const queue::RemoteHeads& heads);

// ---- Start a fix (daemonqueue_fix.cpp; docs/queue.md, "Fix with an agent") ----
// All off the event loop.

// The conflicts of a unit's accepted work with where its PR goes, or would
// go. `error`: where that is isn't known yet.
struct FoundConflicts {
    QString error, onto;
    TargetConflicts conflicts;
};
FoundConflicts findConflicts(const QString& root, const queue::StackReady& rd, const QString& def, IntegrationCache& cache);
// The checks that failed on a unit's PR at the accepted commit, as origin and
// GitHub had it just now (the caller asks). `start`: the accepted commit, or
// that with its base merged in. `error`: why they can't be fixed from there.
struct FoundChecks {
    QString error, checks, target;  // `target`: the branch the PR goes onto
    QJsonArray failed;
};
FoundChecks findFailedChecks(const QString& root, const FixableUnit& unit, const QString& start, IntegrationCache& cache);
// The checks of `pr` that ran and failed, the first few with the end of their log.
QJsonArray failedChecks(const QString& root, const queue::RemotePr& pr);

// ---- Re-run CI (daemonqueue_rerun.cpp; docs/queue.md, "A check GitHub stopped") ----

// The GitHub Actions job a check's URL names, when it's in `pr`'s repository.
struct ActionsJob {
    QString host, repo, run, id;
};
std::optional<ActionsJob> actionsJob(const QJsonValue& check, const queue::RemotePr& pr);
// Off the event loop: `pr`'s checks with why GitHub stopped the ones it did.
// Each job is asked about once, whatever came of it; after 20 seconds the
// rest wait for the next lookup.
QJsonArray checksWithReasons(const QString& root, const queue::RemotePr& pr, IntegrationCache& cache);
// The PR kept under `key` (prKey), with what came of Re-run CI and Update branch.
queue::RemotePr knownPr(const QString& key, IntegrationCache& cache);
// `f`'s fixTip and fixCommits: the unit's branch's tip and its commits on top
// of the accepted one, when you started a fix there (by `f->contains`), but
// for the merges of its base the PR's head on origin (`prHead`) has already
// (`f->onlyBaseMerges`), which it started from.
void fixCommits(const QString& root, const queue::IntegrationUnit& u, const QList<queue::Item>& items, const Refs& refs,
                const QString& prHead, queue::IntegrationFacts* f);
// Commits from `from` to `to`, counted along the branch: a merge is one.
int countCommits(const QString& root, const QString& from, const QString& to);
// Why Update PR can't accept a fix's commits, `from` (accepted) to `tip` (as
// the card showed it), as things are now. Empty when it can.
QString fixRefusal(const QString& root, const QString& branch, const QString& from, const QString& tip, const QString& worktree);

// Off the event loop: a disposable worktree, its folder and git's record of
// it gone; what went wrong, if anything. The caller checks that it's one.
QString removeDisposable(const QString& root, const QString& dir);
// Off the event loop: look these up now and keep the answers. True when
// what's known changed (an answer, or whether it could be had).
bool integrationLookUp(const QString& root, const IntegrationLookups& what, IntegrationCache& cache);
// Off the event loop: queue::depsMet's `landed` for after_mode: merged items
// (queue::landing), from git and what `cache` knows of GitHub, each item's
// answer worked out once. `target` is the default branch's commit
// (branchCommit). A PR whose answer is due goes to `next`, or with `refresh`
// is asked about now. What it's given must outlive it.
queue::Landed landedCheck(const QString& root, const QList<queue::Item>& items, const QString& def, const QString& target,
                          IntegrationCache& cache, bool refresh, IntegrationLookups* next);
// Off the event loop: every open item's `overlap` (queue::overlaps), by id.
// What's merged comes from `views` (integrationViews of every unit) and
// `isMerged` (its branch is in the default one); what an item changed from its
// branch's commits (kept in `cache`) and its worktree. Advice: nothing that
// decides what starts calls it.
QHash<QString, QJsonObject> overlapViews(const QString& root, const QList<queue::Item>& items, const QString& def, const Refs& refs,
                                         const QJsonArray& views, const queue::IsMerged& isMerged, IntegrationCache& cache);
// origin's `branch` as origin has it now: its commit, empty when origin has
// none. False, with `why`, when origin couldn't be asked or answers more
// than one.
bool originHead(const QString& root, const QString& branch, QString* sha, QString* why);
// Whether `s` is a whole commit id (lowercase hex, SHA-1 or SHA-256), never a
// name or a short id.
bool isCommitId(const QString& s);
// The commit of a full ref name ("refs/heads/main"); empty when there's none.
QString branchCommit(const QString& root, const QString& ref, Fetch fetch = Fetch::WhenMissing);
// A local branch's commit (queue::Tip), each asked of git once.
queue::Tip tipsOf(const QString& root);
void queueTrust(const QString& root, const queue::Item& item);
// A merged PR whose answer says which commit it had and which one merged it:
// it never changes, so it's never asked about again.
bool settled(const queue::RemotePr& pr);
// Off the event loop: queue_audit's whole reply for `id` (a stack or item;
// empty: the whole queue). Asks origin before and after, and GitHub about the
// recorded PRs; never fetches, pushes or writes anything but `cache`
// (daemonqueue_audit.cpp).
QJsonObject landedAudit(const QString& root, const QString& id, IntegrationCache& cache);

}  // namespace daemonqueue
}  // namespace cortlandd
