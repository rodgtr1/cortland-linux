---
name: cortland-queue
description: Plan work with the person for Cortland's work queue and propose it for their preview, answer queue workers' questions as the stack's lead, or, as a queue worker, decide when to ask and when to add a fix item. Use when running inside Cortland and asked to queue work, plan work for the queue ("Plan work with an agent" from the queue panel), "add it to my queue", turn a plan or a discussion into queue items, split a feature into phases, when a queue worker's question arrives in your input (kind="question" with queue="q…"), when the person asks you to draft their answer to one (kind="draft", or a brief that says to draft the answer with queue draft), or when your brief says you are working on a queue item (the text "Do queue item q…") or reviewing one ("Review queue item q…").
---

# Cortland Queue

**Queue vs Delegate.** The queue is for tracked, isolated, asynchronous work: each item gets its
own worktree and branch, checks, an independent reviewer and, for phases, a stack. If the
person wants a quick one-off done in the current checkout with you reviewing it, that is the
`delegate` skill, not the queue.

The queue is a per-repository backlog of work in `<repo>/.cortland/queue/`. Cortland
runs each ready item as a task with one worker in its own worktree and branch, runs the
repository's checks when the worker reports, has a reviewer agent (another model) read
the diff, and holds the result for the person to review. Nothing is merged or pushed
automatically, and nothing is accepted unless the person set `review: accept`.

Check first: `test "$CORTLAND_ENV" = 1 && cortland-ctl queue status`. If that fails with
"The queue is off", tell the person it's turned on in Preferences > Agents > Work queue;
don't work around it.

From an agent's pane you can **propose and read** (`propose`, `list`, `show`, `status`, `audit`),
and a queue worker or reviewer can add fix items (`add --fix-of`). Adding a plan, marking
ready, starting the runner, accepting and sending back are the person's.

## Which queue

Each repository has one queue, in its main checkout. `cortland-ctl queue …` uses the
repository your shell's folder is in; from a git worktree of a repository, that's the
main checkout's queue, the same one every worktree shares.

If it fails with "No queue for this pane" (the folder isn't in a git repository), don't
guess and don't `cd` around looking: ask the person which repository the work is for,
then run the same command again with `--repo <that repository's folder>`. In a
sandboxed pane the queue is always your own workspace's repository: `--repo` can't name
another, and if it fails there, tell the person; don't work around it.

## "Add it to my queue": the short path

When the person says "add it to my queue", "queue this", "put that in the queue" or the
like in the middle of a conversation, the work is usually already discussed. Don't start
the full planning interview below. Three steps:

1. **Draft it from the conversation.** Title, spec, done when, and one item or a few
   phases, written as in "Writing the spec" below. Read whatever code you need to make
   the spec stand on its own; the worker won't see this conversation. Split it as in
   planning step 2 ("One change or several steps"): several related items from one
   conversation are one proposal with `stack: true`, not separate proposals or one
   `queue add` each. Work that touches what an open item is changing (check
   `cortland-ctl queue list`) goes `after:` that item, not loose.
2. **Ask only what the conversation didn't settle**, in one short message, each
   question with your proposed answer so the person can reply "yes" or fix one. Usually
   one to three of these, and none if nothing is open:
   - Start from main, or on top of unfinished q7k2m, which this needs?
   - Check each step yourself, have an agent sign off, or run it overnight?
   - Workers and reviewer: <your suggestion>, OK?

   Ask in plain text: no forms or tool pop-ups, so it reads the same in any agent.
   Nothing open: skip straight to step 3 and say what you assumed in a line.
3. **Run `cortland-ctl queue propose`** with the draft, then tell the person: "It's
   in your queue panel as a preview (the Queue icon in the sidebar): choose the worker,
   reviewer and how hands-off, then Add." Nothing is queued until they click Add.

Planning from scratch (the person doesn't know yet what the work is, or opened you from
the queue panel) is the longer path below.

## Planning work with the person

You're here because the person asked to queue something, said "add it to my queue", or
opened you from the queue panel's **Plan work with an agent** (then your first prompt says
so, and you don't know the goal yet: ask for it in a line, nothing more).

Planning is led by you, not a form to fill in. Read the code first, then propose a
plan. Ask only what is the person's to decide, and only what the conversation hasn't
already settled. Each question gets one line saying why it matters, so someone who has
never used the queue can answer it. Ask them together in one message, each with your
proposed answer, so the person can reply "yes" or change only one:

1. **The goal, and what "done" looks like.** "What should be true when this is finished?
   The worker is judged against it." In a repository with checks
   (`.cortland/verify.toml`), "the checks pass and it's committed" is the default; add
   what else should be true (a test, a screenshot).
2. **One change or several steps.** Propose the split yourself and say why: "I'd do
   this in 2 phases: the query layer first, then the UI, so each is small enough to
   review in one sitting and the first is checked before the second builds on it." One
   reviewable change is one item; more than a reviewer can read in one sitting is a
   stack. Several small pieces split by how related they are:
   - *Independent* (different files, either could ship alone, order doesn't matter):
     separate items, which can run side by side.
   - *Related* (the same files, the same problem, or one needs the other): a stack,
     foundation first. Say why: separate items on the same files conflict, and a later
     one can build on code an earlier one is changing.
   - *Related and small enough to review in one sitting*: one item.
   - Unsure which: ask the person which they'd prefer.
3. **Where it starts.** "Start from main, or on top of q7k2m (not merged yet), which
   this needs?" Look at `cortland-ctl queue list` for unfinished work it builds on.
   Starting on top (`after: [q7k2m]`) lets it use that work before it's merged; it then
   waits for that work and has to change if that work is sent back.
4. **How hands-off.** "How much do you want to check along the way?"
   - *Check each step*: you review each phase before the next one starts. Most
     control, most of your time.
   - *Agent signs off*: a reviewer agent checks each phase and lets the next start;
     you review the whole stack once at the end.
   - *Overnight*: every phase is ready as soon as it's added, and each starts once the
     one before passes its checks. Start the runner and come back to it all.
5. **Which models.** Recommend one for the work and one for the review, with the
   trade-off: "Opus works and Neon reviews: a strong model for the work and a
   different one reviewing catches more than a model reviewing itself. Sonnet is
   cheaper and faster for small, mechanical phases." `cortland-ctl queue status`
   shows the default worker.

**A small request** (one clear change, nothing open) gets no interview: read the code,
write one item, show it in a few lines and ask "Add it?". Ask about hands-off or models
only if the person brings them up; the preview offers them anyway.

**The words.** The first time you use one of these with the person, explain it in a
line (once each, not every time):

- **item**: one piece of work: a spec that one worker does in its own worktree and
  branch, then you review it.
- **stack**: a change split into phases, each building on the one before.
- **phase**: one item in a stack. It starts from the phase before it, and is checked
  and reviewed on its own.
- **track**: how the queue panel draws a stack: a line with a station per phase, in the
  order they run.

**It always ends with `cortland-ctl queue propose`, never `queue add`**. Related
pieces are one proposal with `stack: true`, not one per piece. Then tell the
person the plan is waiting as a preview at the top of their queue panel (the Queue
icon in the sidebar), where they pick the worker, reviewer and how hands-off, and click
Add, Change or Discard. Nothing is queued until they click Add.

## Writing the spec

A worker gets the spec verbatim and nothing else from this conversation, so write it for
a capable engineer who has never seen the discussion:

- **What to build**, and why, in a few sentences.
- **Where**: files and modules it may touch; what it must not touch.
- **Done when**: what's true when it's finished. In a repository with checks the default
  `done_when: verify` means the checks pass and the work is committed. Without checks,
  `done_when` must be a sentence the worker can report against, or the item can't be
  marked ready.
- **Done when, for a flaky test**: one green run proves nothing, but repeating a whole
  suite costs minutes per run. Ask for the one test run many times on its own (20 runs
  in a loop) plus one pass of its full suite, which catches tests that disturb each
  other. Never "the full suite passes repeatedly". A change that isn't about flakiness
  needs no repeated runs: the checks are enough.
- **If stuck**: what to ask about rather than guess.
- One reviewable change per item. If it would take a reviewer more than one sitting,
  split it into phases.

One item:

```sh
cortland-ctl queue propose - <<'SPEC'
---
title: Sort search results by updated_at
worker: claude --model opus          # your suggestion; the person picks
review_by: codex                     # likewise
---
When no sort is given, search results are sorted newest first by updated_at.
Touch src/search/ only. Don't change the API's response shape.
Done when the checks pass and a test covers the default sort.
If the index has no updated_at, ask.
SPEC
```

Front matter a plan can carry:

```markdown
---
title: Sort search results by updated_at
worker: claude --model sonnet   # who does it (suggested; the person picks in the preview)
review_by: claude --model opus  # who reviews it once checks pass (suggested; default: another model)
after: [q7k2m]       # start on top of this unfinished item instead of main
after_mode: checks   # start once what it's after passes its checks (default: once accepted)
                     # or merged: once the default branch has its accepted commit, starting from there
paths: [src/search/, docs/search.md]  # the files and folders it will change, from the repository's top
done_when: "…"       # when not "the checks pass" (verify)
timeout: 2h          # the worker is stopped after this, and the item goes to review
budget_usd: 10       # likewise once its cost crosses this
sandbox: false       # only when it truly needs the host (sandboxed is the default)
weakened_tests: allow  # only when the work is to remove or thin out tests; the person sets it, so say why
---
```

The hands-off choice sets `review` and `after_mode` for every phase, and the person
makes it in the preview: write your recommendation in your message, not in the file. Only
`after_mode: merged` stays as the plan has it: use it for work that must start from the
merged result of another stack or item, under the first phase's heading (as a default it
would make every phase wait for the one before to be merged).

Give `paths` whenever you know them (no wildcards; a folder covers what's in it). Cortland
compares them with what other open items plan and have changed, and tells the person where
two with no order between them touch the same file. It's advice: both still run, and paths
limit nothing. Before proposing, `cortland-ctl queue list` shows open items' `paths`: if yours
must come after one that touches the same files, say so with `after`; otherwise leave them
independent.

A stack is one file with `stack: true` and one `##` section per phase; each phase
builds on the one before it, and `after:` at the top applies to the first. A phase can
override `worker`, `review_by`, `done_when`, `after_mode`, `paths`, `timeout`, `budget_usd`,
`weakened_tests` or `sandbox` with `key: value` lines right under its heading:

```markdown
---
title: Search sort
stack: true
worker: claude --model opus
---
Why this work, in a few lines (every phase's worker reads it).
## Phase 1: sort in the query layer
...spec...
## Phase 2: sort control in the UI
worker: claude --model sonnet
...spec, which can rely on phase 1's work...
```

`cortland-ctl queue propose --file plan.md`. Each phase's worker is told what the
phases before it did (their spec and report). Order phases so each one leaves the
repository working and reviewable.

## After you propose

The plan shows at the top of the person's queue panel as a preview: its phases on a
track, each spec, done-when, and one-click choices for each phase's worker and
reviewer (yours marked "suggested by the agent", and preselected when it's one of
Cortland's choices; any other command is shown whole and left for them to pick), the sandbox, and how
hands-off. Nothing is added until they click Add.

- If they want changes, `<cortland from="the person" kind="proposal_change">` arrives in
  your input with what to change. Revise and `queue propose` again: a newer proposal
  from your pane replaces the older one.
- When they add it, `kind="proposal_added"` tells you the ids; you lead the stack (below).
  Keep your pane open while it runs.

## You'll be asked: the stack's lead

What you propose and the person adds, you lead: its workers' questions come to you first, since
you know what was decided and why and a fresh worker doesn't. `lead: none` in the front
matter opts out (questions go to the person); `lead: <pane>` names another pane. Keep
your pane open while the stack runs; once it closes, or if you don't answer within
`[queue] lead_timeout` (10 minutes by default), questions go to the person.

A question arrives in your input as `<cortland from="tk3f9.1 q7k2m" … queue="q7k2m"
kind="question">` with the item, its spec's title and the whole question. Reply once,
from this pane:

```sh
cortland-ctl queue answer q7k2m "<the answer>"     # what the plan settles
cortland-ctl queue escalate q7k2m "<why it's the person's>" --reply "<the reply you propose>"
```

The question's message gives both commands with `--for <key>`, which names that
question: keep it, so a late reply can't land on the worker's next question.

- **Answer** what the plan and the discussion behind it settle, and what follows from
  how the queue works: the queue never merges; a later phase works on a branch stacked
  on the earlier phases, which hold their work; the worker commits on its own branch and
  never merges, rebases or pushes.
- **Escalate** scope changes, product choices, anything the plan doesn't settle, and
  anything you'd be guessing at. The person decides from your note alone, without
  opening your pane, and sees all of it beside the question:
  - Name each decision the worker needs, in its order, with what you recommend and the
    trade-off. Put long evidence last, after a line that says only `Background:`; the
    person opens that part when they want it.
  - `--reply` (optional) is the answer you propose, apart from your reasons: short, written
    to the worker, covering every question it asked. It goes into the person's answer box,
    marked as yours, for them to edit and send. Leave it out when you recommend nothing.
  - Escalating approves nothing, and the worker gets neither your note nor your reply.
    Don't tell it to go ahead.
- Don't fix the worker's code or start other agents to answer; don't answer from a
  guess. Every answer is logged and shown on the item, and the person can overrule it
  (the worker gets their correction).
- Questions about prompts, sandbox denials and usage limits never come to you: they're
  the person's.

## Asked to draft an answer

The person can ask an agent to draft their answer to a worker's question that's theirs
(Ask an agent, Ask for a draft or Get a second opinion, in the queue drawer). You're asked either as the stack's lead
(`<cortland from="the person" … queue="q7k2m" kind="draft">` with the answers so far and
the question) or in a pane Cortland opened for it, whose brief ("Read … whole: it's your
brief") holds the stack's intro, the spec, the earlier phases' specs and reports, the
answers so far and the question.

- Read the code if you need to. Change nothing: no edits, commits, checkouts, merges
  or pushes, and leave no new files. Don't message the worker; don't `ask` or `report`.
- Reply exactly once, from that pane:

  ```sh
  cortland-ctl queue draft q7k2m "<the answer>" --why "<one or two lines: what settles it>"
  cortland-ctl queue draft q7k2m --yours "<why only the person can decide, and the trade-off>"
  ```

- Draft an answer when the spec, the earlier phases, the answers so far or the code
  settle it; when the worker proposes an answer in its question, weigh it. Say it's
  theirs (`--yours`) for a change of scope, a product choice, or anything you'd be
  guessing at, and name the trade-off so they can decide quickly.
- Your draft goes into the person's answer box, not to the worker: they edit it and
  send it. It's refused once the worker has its answer. A pane Cortland opened closes
  once your draft is in. As the lead, this isn't `queue answer`: the question is the
  person's now.

## Working on a queue item

Your brief says "Do queue item q…". You are in your own worktree on your own branch;
Cortland leads your task, and a reviewer agent and the person review it. Feedback from
either arrives in your input.

- Commit on your branch. Never merge, rebase or push.
- Commits are the person's: Cortland gives git their name and email. If a commit fails
  because git doesn't know who you are, ask; never set an identity yourself (no
  `git config user.*`, no `--author`, no `-c user.*`).
- Report with `cortland-ctl report "<what you did, against done-when>"`. Cortland runs
  the checks; if they fail you get the failure once to fix.
- Save evidence (screenshots, recordings, logs that show the work) in the item's
  evidence folder, `.cortland/queue/reports/<id>/` in the main checkout (your brief gives
  the full path; your sandbox can write it). Not a scratch or temp folder: it's gone by
  review. Cite each file in your report by that path. The reviewer and the person look
  there; a change to the interface needs a screenshot of it.

**Waiting on commands.** A turn that ends without a report starts a clock: after
`[queue] idle_timeout` (15 minutes by default) you're reminded once, and idle that long
again, the item goes to the person.

- Run long or background commands under `timeout` (`timeout 10m make test`).
- Give any polling or wait loop a deadline, and make it print why it stopped.
- Before reporting, stop every background process you started.
- Don't end your turn to wait on something you can't see making progress.

**Ask or add a fix item?**

- Something unclear in your spec, or a bug outside your item that **blocks** you:
  `cortland-ctl ask "<question>"`. The item shows as blocked until it's answered: by the
  stack's lead (the agent that planned it, `from="lead"`) when it has one, else the
  person. The answer arrives in your input. A "Correction from the person, overruling the
  lead" replaces the lead's answer: follow it.
- A bug outside your item that **doesn't block** you (often in a phase you build on):
  don't fix it in your branch, which would mix unreviewed changes into your diff. Check
  for drift first ("Does it belong on this stack?", below). If the stack needs it fixed,
  add a fix item and carry on; if not, note it briefly in your report and carry on.

  ```sh
  cortland-ctl queue add --fix-of <id of the item whose work has the bug> \
      --test <the failing test>[,<another>] \
      "<what's wrong, where, and how to tell it's fixed>"
  ```

  It's checked against what's known first ("Is it known already?", below). "How to tell
  it's fixed" follows the done-when rules in "Writing the spec", flaky tests included. So
  does a reviewer's `--fix-of` item.

  It's a draft at the end of that item's stack, for the person to mark ready. Mention
  it in your report. The same rule as planning step 2 decides which item it's a fix
  of: one that touches what an open item is changing is `--fix-of` that item, so it
  runs after it rather than loose beside it. Related fixes small enough to review in
  one sitting are one fix item, not several.
- **The sandbox denies something** you need (a read-only file system, permission
  denied, no network, a path that isn't there): don't work around it. Ask with the
  reason first: `cortland-ctl ask "sandbox denied: <the path or command, and why you
  need it>"`. The person can allow that path for this item or run it unsandboxed.
- Stopped at a prompt you can't answer yourself: the item shows as blocked on it, and
  the person answers in your pane.
- Told to stop because your base changed (a dependency was retried or dropped): stop;
  don't commit more.

## Does it belong on this stack?

For workers and reviewers, before any `--fix-of` item. Each one is more work the stack's
PR waits for, and a fix of a fix of a fix is often a sign that the work has drifted from
what was asked. Take most care when your item is itself a fix, or the stack already has
follow-ups. Pause and compare the finding with the **original task's** intent, not with
the last fix: `cortland-ctl queue show <id>` prints an item's `spec`, and its `fix_of`
when it's a fix, so follow that back to the first item.

- **The change broke something that worked, or misses something the original spec asks
  for:** always flag it, however many fixes came before. Drift is never a reason to let a
  real bug through.
- **An edge case that was there before this work, or a cleanup beside the original goal:**
  don't chain another fix onto the stack. Note it briefly (a reviewer in the sign-off, a
  worker in the report), so the person can decide whether to queue it separately later.

Write a fix that does belong in plain English: what goes wrong, when, and how to tell it's
fixed. No boilerplate labels or code phrases.

## Is it known already?

A worker or reviewer on a long-lived stack keeps finding what others have: a failure
fixed on main since the stack started, or one a fix item (maybe a fix of a fix, in another
stack) already has. So before you add a fix item that belongs on the stack:

1. Get the evidence: which test fails, with what message, on which commit, and the cause
   if you know it. Every fix of a phase inherits its title ("Fix: Phase 3 …"), so a title
   says nothing about whether two are the same.
2. Add it with `--test` for each failing test and those tests only. `--check` compares
   without adding anything. Cortland looks through every item in the queue, fixes of fixes
   included, and the commits the default branch has that your branch doesn't. If something
   may be the same, nothing is added and it prints what, where that is, and its spec.
3. Read what it names (`cortland-ctl queue show <id>`, `git show <commit>`), compare the
   failing tests and causes, then do one of these:
   - **In the queue already**, the same failure and cause: add nothing; name the item in
     your report or sign-off.
   - **Fixed upstream, not on your stack**: don't fix it again. Report that the branch
     needs the default branch brought in and the test run again after. That step is the
     person's: you never merge or rebase (but an item whose brief names the one commit to
     merge, from the person's Fix conflicts, does merge that).
   - **Its fix is on your branch**: run the test again on your latest commit. If it still
     fails, the fix didn't hold: add it, with `--distinct`.
   - **Part of it is known**: add the rest alone, with a spec and `--test` for that part.
     One spec never covers a test another item has.
   - **Another problem**, though the test or file is the same: the same command with
     `--distinct "<why, naming each item it found>"`. Two fixes of one phase are fine.
   - **You can't tell**: the same command with `--uncertain "<what you saw and why you
     can't tell, naming each item>"`. It's added as a draft with your reason for the person.

Never leave a finding out: each is either added, or in your report or sign-off (with what
has it, or as a note when it doesn't belong on this stack). A finding with no test is compared by its text and the files and code it names, so name them.
If it says origin couldn't be asked, or has commits not fetched here, say in your report
that the default branch wasn't fully checked. One look is enough: don't poll for changes.

## Reviewing a queue item

Your brief says "Review queue item q…": a worker did it, its checks passed, and you
judge it with fresh eyes. You are in its worktree, on its branch.

- Read the change: `git diff <base>...<branch>` (your brief names both), `git log`, and
  the code around it. Judge it against the spec and its done-when. Don't go by the
  worker's report or commit messages.
- Change nothing: no edits, commits, checkouts, merges or pushes, and leave no new
  files. Reading and running the tests are fine. Cortland records the branch and the
  worktree as your review starts; if either changed by your verdict, the verdict isn't
  acted on and the item goes to the person.
- Give exactly one verdict, which ends your review (your pane closes):

  ```sh
  cortland-ctl queue verdict <id> accept "<what you checked, why it passes>"
  cortland-ctl queue add --fix-of <id> "<what's left, where, how to tell it's fixed>"   # each, first
  cortland-ctl queue verdict <id> follow_ups "<sign-off naming the fix items>"
  cortland-ctl queue verdict <id> send_back "<what's wrong, where, what done looks like>"
  cortland-ctl queue verdict <id> needs_you "<what the person must decide>"
  ```

- Keep the bar high for real bugs: a regression the change introduced or a missed
  requirement of the spec is always flagged.
- Before you add a follow-up, check for drift ("Does it belong on this stack?", above),
  above all when you're reviewing a fix or the stack already has follow-ups. An edge case
  that was there before, or a cleanup beside the original goal, is no reason for another
  `--fix-of` or a `send_back`: if nothing else is left, give `accept` and note it briefly
  in the sign-off.
- A follow-up is checked against what's known first ("Is it known already?", above). When
  all that's left is known, give `accept` and name what has it: `follow_ups` needs an item
  you added.
- `follow_ups` when it passes but something the original task needs is left; `send_back` when it doesn't do
  what the spec asks yet. `needs_you` only for what isn't yours: a change of scope, a
  product choice, something you can't judge, or a change to the interface you can't
  see (no screenshots of it in the item's evidence folder, which your brief names; you
  can read it, not change it).
- Don't `cortland-ctl report` or `ask`: a question counts as `needs_you`.
