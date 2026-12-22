#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

// Whether accepted work can be merged as its target is now (docs/queue.md,
// "Merge readiness"): the accepted commit combined with the target branch's
// commit, tried with git merge-tree, and that combination's checks. Every
// answer is for one exact pair of commits, so it stops counting when either
// moves. Pure: the daemon runs git and the checks (daemoncandidate.cpp).
namespace queue {

// What git merge-tree said about merging the accepted commit into the target.
struct MergeTrial {
    bool ok = false;   // git answered
    bool clean = false;
    QString error;     // why git couldn't say
    bool tooOld = false;  // git has no merge-tree --write-tree (before 2.38)
    QString tree;      // the combined tree (clean only)
    // The files in conflict: [{path, kind ("contents", "modify/delete", …),
    // why}], each once, in git's order.
    QJsonArray files;
};
// From `git merge-tree --write-tree --name-only -z --messages`: its output,
// exit code (0 clean, 1 conflicts, anything else: it couldn't) and stderr.
MergeTrial mergeTrialFrom(const QString& out, int exitCode, const QString& err);

// One file in conflict as a line: "path: why · main: 1a2b3c4 subject ·
// accepted: …", from its {path, why, target: [commits], accepted: [commits]}.
QString conflictLine(const QJsonObject& file, const QString& targetBranch);

// What Fix conflicts (docs/queue.md) asks of the worker: merge `target`,
// origin's `targetBranch`'s commit, into its branch, which starts from the
// accepted `head`, and settle `files` (paths) keeping what both sides meant.
QString conflictFixSpec(const QString& title, const QString& targetBranch, const QString& target, const QString& head,
                        const QStringList& files);

// A failed GitHub job's log, as gh run view --log-failed prints it, cut to
// what's worth a worker's time: its last lines up to the last error, without
// gh's columns, times or colours, at most `maxLines` lines and `maxBytes`.
QString failedLogExcerpt(const QString& log, int maxLines = 60, int maxBytes = 4000);

// What Repair PR (docs/queue.md) asks of the worker: make the checks that
// failed on the PR's head `commit` (`branch` on origin) pass. `failed`:
// [{name, summary, url?, log?}], log an excerpt.
QString repairPrSpec(const QString& title, const QString& prUrl, const QString& branch, const QString& commit,
                     const QJsonArray& failed);

// Start a fix (docs/queue.md, "Start a fix"): what the agent you fix a pull
// request with is told. The problem is the `files` in conflict with `target`
// at `targetCommit`, else the checks that `failed` (as repairPrSpec's). What
// it commits on `branch` is yours to accept with Update PR (Open PR, without
// a `prUrl`).
struct FixBrief {
    QString unit;  // the stack or loose item
    QString title;
    QString prUrl;
    QString branch;
    QString commit;  // the accepted one, where its worktree is
    QString target;
    QString targetCommit;
    QStringList files;
    QJsonArray failed;
    bool hasCI = false;      // GitHub runs checks on the PR
    bool hasChecks = false;  // Cortland has the repository's
};
QString fixBrief(const FixBrief& b);
// Whether `argv` started `unit`'s fix (any unit's, without one): its brief is
// known by how it starts.
bool startsFix(const QStringList& argv, const QString& unit = {});

// What checks on the combined commit came to, from verify's answer ({ok,
// error, result}): "passed" only when every check passed on exactly `commit`,
// in a checkout that was clean and stayed as it was; "failed" when one
// didn't; else "error" (they couldn't run, or what they found isn't for that
// commit), with `why`.
QString candidateOutcome(const QString& commit, const QJsonObject& response, QString* why);

struct CandidateFacts {
    QString branch;        // the accepted branch,
    QString head;          // the accepted commit,
    QString branchTip;     // and where the branch is now (empty: it's gone)
    QString targetBranch;  // what it would be merged into,
    QString target;        // that branch's commit (empty: not known),
    bool targetHere = false;  // and whether this repository has it
    bool hasOrigin = true;    // false: no origin to publish to, so no Fix conflicts
    // Origin and the PR were asked just now, so `target` and what the PR has
    // are current; else nothing is called ready.
    bool fresh = false;
    // What would be merged is the accepted commit: its PR has it, or there's
    // no PR yet.
    bool headOnPr = true;
    MergeTrial trial;      // of `head` and `target`
    // A check under way: {head, target, state, reason?, started?, step?,
    // step_index?, steps?, line?}
    QJsonObject running;
    QJsonObject last;      // the last one kept: {head, target, outcome, why, commit, checks, at}
};
// {state, headline, reason, tone, ready, head, target, target_branch, files?
//  (each with its `line`), checks? (those that didn't pass), checked_at?,
//  commit?, outdated? {head, target, outcome, moved}, action?, label?, note?,
//  started?, step?, step_index?, steps? (checking: when its checks began,
//  and the command running, 1-based, of how many), line? (checking: that
//  command's last line of output, plain text), expected? (waiting and
//  checking: how long the last check took, or that it builds from scratch),
//  last_ms? (that last check's time)}
//
// state: ready      checked together at exactly these commits, and current
//        passed     checked together, but it can't be confirmed as current, or
//                   the PR doesn't have the accepted commit
//        unchecked  merges cleanly; nothing has checked the combination
//        waiting | checking   its checks wait their turn, or run
//        failed     merges cleanly, and the combination fails its checks
//        conflict   `files` can't be merged: Fix conflicts makes a fix item
//        unknown    `reason` says why it can't be told
// `ready` is true for the first alone. action: check, cancel,
// refresh or fix_conflicts.
QJsonObject candidateView(const CandidateFacts& facts);

}  // namespace queue
