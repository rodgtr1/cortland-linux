#pragma once

#include <QJsonObject>
#include <QString>

// What an item's checks came to, why, and what to do next (docs/queue.md,
// "Why checks failed"). cortlandd works it out once, from the item, its last
// kept check attempt and what git says now, and puts it on queue_list's and
// queue_show's items as `checks_explain`; the queue panel's checks, card and
// drawer, and `cortland-ctl queue why`, all say it from that object, so they
// agree. Pure: QtCore and JSON only (cortland-ctl links it without the
// queue's core).
namespace queue {

// `item`: the item as queue_list gives it (toJson, plus `waiting`).
// `last`: its last check attempt (reports/<id>.attempts.jsonl), {} for none;
// `attempts`: how many are kept.
// `facts` (what cortlandd read from git now; a key left out is unknown):
//   head          the branch's commit
//   worktree      its worktree is there (bool)
//   dirty         its worktree's uncommitted and untracked files ([paths])
//   worker_pane   its worker's pane is open (bool)
//   upstream      {branch, commit, ahead (commits on it since the pinned
//                 base), contains_base (the pinned base is in it)}: where the
//                 item's base branch is now
//   builds_on     [ids]: items already started on this item's branch
//   updating      an update onto the base is under way (bool)
//
// Returns:
// {status, tone, headline, reason,
//  next: {action, label?, text, enabled, why_not?},
//  timing?: {wait_ms, lock_wait_ms, run_ms, text},
//  failures: [{check, test?, class, label, why}],
//  counts: {regression, baseline, intermittent, environment, unknown},
//  attempt?: {n, of, at, outcome, trigger?, revision?, base_commit?},
//  current? (the attempt was for the branch's commit now), cleared,
//  recheck: {safe, why?},
//  update: {offered, enabled?, branch?, from?, onto?, ahead?, expect_head?,
//           expect_onto?, label?, why_not?}}
//
// status: unchecked, waiting, running, none (no checks in the repo), or the
// last attempt's outcome (pass, fail, not_new, unknown, intermittent,
// waited, stale, couldnt_run). `cleared` only for a pass of the branch's
// commit as it is now: nothing else clears a failure (a replay that passed
// alone, a recheck that hasn't finished, an older pass).
//
// next.action, one thing, never more:
//   none            nothing to do (it passed; the review goes on)
//   wait            checks wait their turn or run
//   worker          new failures went back to the worker (automatic round)
//   recheck         run the checks again as they are: "Recheck"
//   update_recheck  the base branch moved past the pinned base, which fails
//                   too: update the branch onto it and recheck: "Update onto
//                   <branch> and recheck" (queue_update_base, with
//                   update.expect_head and update.expect_onto)
//   review          yours to decide: send back, accept or retry
// `enabled` false: shown, with why_not, but nothing to press.
// tone: done, danger, needs, blocked or sub, for the panel's colours.
QJsonObject checksExplain(const QJsonObject& item, const QJsonObject& last, int attempts, const QJsonObject& facts);

// The explanation as text for a terminal (cortland-ctl queue why): a
// heading line ("<id> · <headline>"), then why, time, failures, attempt,
// next, one per line, indented. Ends with a newline.
QString checksExplainText(const QString& id, const QJsonObject& explain);

// "2m 5s", "51s", "350ms".
QString durationText(qint64 ms);

}  // namespace queue
