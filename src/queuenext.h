#pragma once

#include <QJsonObject>
#include <QString>

// The next step for a stack's (or a loose item's) accepted work, from its
// integration view (queue_list's and queue_show's `integration`; docs/queue.md,
// "Integration" and "The next step"). The queue panel's card, the item drawer
// and `cortland-ctl queue integration` all say it through these, so they agree.
// Pure: QtCore and JSON only (cortland-ctl links it without the queue's core).
namespace queue {

// {status, headline, tone, reason, pr? {label ("PR #7"), url, branch?, onto?,
//  state?}, onto?, remains: [{id, kind, title, in, why?, line}], action,
//  label, enabled, note?, problem?, view_url?, expect_commit?, expect_base?,
//  ci?, pane?, agent?, also?, update?}
//
// `action` is the one thing to do, never more (but for `also` and `update`):
//   open_pr       Open PR (no PR yet): button "Open PR"
//   push_to_pr    Push to PR (the recorded PR lacks later accepts): "Push to PR"
//   preview_push  as push_to_pr, but someone else pushed to the PR's branch:
//                 "Preview update" first, then the push with what it showed
//   start_fix     as one of those three, but the accepted work conflicts
//                 with its target (`merge`); or its open PR, with everything
//                 accepted, conflicts or has a check that failed on GitHub:
//                 "Fix with an agent" (queue_start_fix)
//   rerun_ci      its open PR has checks GitHub cancelled or couldn't start
//                 and none that ran and failed: "Re-run CI" (queue_rerun_ci)
//   go_to_agent   as start_fix, and that fix's agent is open, in `pane` (the
//                 view's `fix_pane`): "Go to agent"
//   refresh       what origin or GitHub has isn't known now: "Refresh"
//   view_pr       nothing to do; the PR has it all (or merged): "View PR"
//   wait          nothing to do yet: `reason` says what it waits for
//   resolve       something changed outside Cortland (closed, diverged, base
//                 or head changed, history it can't see): no update offered
//   open_new_pr   its PR merged without later accepts: no update offered
//   retry         an accept without a recorded commit: retry that item
//   publishing    cortlandd is opening or updating its PR now (the view's
//                 `publishing`): disabled "Opening PR…" or "Updating PR…"
//   none          nothing at all
// A fix you started has commits to accept (status "fix_commits"): the
// headline says how many, and open_pr or push_to_pr accepts them.
// `problem`: the last try's failure, when its caller was gone before it
// ended (the view's `publish_error`).
// With rerun_ci it's why GitHub refused the last re-run.
// `also`: a second button, beside start_fix for a check that failed (it may
// only be flaky): {action ("rerun_ci"), label, enabled, problem?}.
// `update`: Update branch, beside whatever `action` is, for an open PR with
// everything accepted that GitHub says is behind its base: {action
// ("update_branch"), label, enabled, problem?} (queue_update_branch).
// Disabled while GitHub is at it. Not without gh, while its PR is being
// updated, or while a fix's agent is open: that fix couldn't be pushed over
// GitHub's merge.
// `enabled` is false for an update or re-run without gh (`note` says why); resolve,
// open_new_pr and retry never get a button: nothing pushes there.
// `expect_commit` and `expect_base` are what an update must still find
// (queue_stack_pr's expect_commit and expect_base): the accepted commit
// (with a fix's commits, the tip shown, which it accepts) and the base the card showed, so it never publishes or aims elsewhere.
// `agent`: while the fix's agent is open, and there's something to fix or
// commits of it to accept, its line (fixAgentLine), {} when it has none.
// `tone`: done, needs, blocked or sub, for the panel's colours.
// `merge`: the view's `candidate` as it is (queuecandidate.h), when it has one:
// whether the accepted commit merges into its target as both are now. Its
// own action (check, cancel, refresh, start_fix) never publishes; start_fix is
// go_to_agent here too, with `pane`, while the fix's agent is open.
// `ci`: GitHub's checks on the open PR's head, {state (none | pending | pass |
// fail), checks: [{name, state, summary, url?, stopped?, runner?, rerun_error?}]}, only while that head is the
// accepted commit, or that with only its base merged in (the view's
// `updated_head`). The headline says what they came to.
QJsonObject nextStep(const QJsonObject& integration, bool gh = true);

// What a fix's agent is doing, in words, from the view's `fix_agent` (or a
// queue_activity event's `agent`): {state (working | waiting | unknown), text,
// tone (run | needs | sub), since?}, or {} when there's nothing to say.
// `commits`: it has some to accept, so a turn that ended isn't a wait.
QJsonObject fixAgentLine(const QJsonObject& agent, bool commits);

// What an agent is doing, wherever it's said: "Running tests · 6m", from
// {text, since} (agentactivity.h); the time from a minute on. {} gives "".
QString doingText(const QJsonObject& doing, qint64 nowMs);
// What an agent's pane is for, from cortlandd's `agent_work` for it
// (docs/cortlandd.md): "Fixing sswvc · <title>", "Working on …",
// "Reviewing …" or "Leads …", or for a lead whose turn is over while its worker
// is at it "Leads qczcd · its worker is running tests · 6m". "" when it's for
// nothing Cortland knows.
QString workForText(const QJsonObject& work, qint64 nowMs);

// The view as text for a terminal: a heading line ("<title> (stack s…):
// <headline>"), then PR, accepted, published, what remains, why, next and
// evidence, one per line, indented. Ends with a newline.
QString integrationText(const QJsonObject& integration, bool gh = true);

// The landed-work audit (queueaudit.h's audit) as text for a terminal.
QString auditText(const QJsonObject& audit);

// A timeline's current step in words (queuetimeline.h's `now`).
// "<1m", "50m", "2h 19m".
QString stepTime(qint64 ms);
// "Fixing what the reviewer found · round 3 · 2m (1h 16m in all)", from `now`.
QString stepLine(const QJsonObject& now, qint64 nowMs);
// "Fixing what the reviewer found · round 3 · 2h 19m so far".
QString stepHeadline(const QJsonObject& now, qint64 nowMs);

// queue_overview's answer as text for a terminal: each repository, then what
// needs the person and what's at work, one entry per line or two.
QString overviewText(const QJsonObject& overview, qint64 nowMs);

// queue_overview's answer as the queue panel's All list (docs/queue.md, "This
// repo and All"): [{root, label, entries, idle?}], in its order. An entry is
// {id, title, status, role (needs | blocked | running | done | sub), action?
// ("answer" | "review" | "plan" | "pr"), count? ("2 of 5"), stack?: its title};
// a stack is one, at the phase that needs the person, else the one at work.
// `id` is the item's, or the unit's of accepted work, or the plan's. `idle`:
// "3 waiting · 1 draft", the items no entry stands for.
// Accepted work with no open PR (action "review") has its card's headline, or
// "Accepted, ready for a PR" with nothing in its way, and `next`, nextStep's,
// when that has a button; `tip?`, as below.
// An open PR's (action "pr") is "PR #37 · Release notes" with nextStep's
// headline, and `next`, that step; `url`, the PR's; `tip?`, more about it. When
// it can't be asked about now, the headline is the last known one, `checked`
// says how old that is, and `next` is what the PR's card offers: Refresh.
QJsonArray overviewList(const QJsonObject& overview, qint64 nowMs);

}  // namespace queue
