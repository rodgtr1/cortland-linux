---
name: cortland-queue
description: Write specs and stacks for Cortland's work queue and add them as drafts, answer their workers' questions as the stack's lead, or, as a queue worker, decide when to ask and when to add a fix item. Use when running inside Cortland and asked to queue work, plan work for the queue, turn a plan or a discussion into queue items, split a feature into phases, when a queue worker's question arrives in your input (kind="question" with queue="q…"), or when your brief says you are working on a queue item (the text "Do queue item q…") or reviewing one ("Review queue item q…"). Experimental: needs [queue] enabled = true.
---

# Cortland Queue

The queue is a per-repository backlog of specs in `<repo>/.cortland/queue/`. Cortland
runs each ready item as a task with one worker in its own worktree and branch, runs the
repository's checks when the worker reports, has a reviewer agent (another model) read
the diff, and holds the result for the person to review. Nothing is merged or pushed
automatically, and nothing is accepted unless the person set `review: accept`.

Check first: `test "$CORTLAND_ENV" = 1 && cortland-ctl queue status`. If that fails with
"The queue is off", tell the person it's turned on in Preferences > Agents > Work queue;
don't work around it.

From an agent's pane you can only **propose, add drafts and read** (`propose`, `add`,
`list`, `show`, `status`). Marking ready, starting the runner, accepting and sending back
are the person's. Say what you proposed or added, and what waits on them.

## Planning: writing a spec

A worker gets the spec verbatim and nothing else from this conversation, so write it for
a capable engineer who has never seen the discussion:

- **What to build**, and why, in a few sentences.
- **Where**: files and modules it may touch; what it must not touch.
- **Done when**: what's true when it's finished. In a repository with checks
  (`.cortland/verify.toml`) the default `done_when: verify` means the checks pass and
  the work is committed. Without checks, `done_when` must be a sentence the worker can
  report against, or the item can't be marked ready.
- **If stuck**: what to ask about rather than guess.
- One reviewable change per item. If it would take a reviewer more than one sitting,
  split it into phases.

```sh
cortland-ctl queue add --title "Sort search results by updated_at" - <<'SPEC'
When no sort is given, search results are sorted newest first by updated_at.
Touch src/search/ only. Don't change the API's response shape.
Done when the checks pass and a test covers the default sort.
If the index has no updated_at, ask.
SPEC
```

Options: `--worker "claude --model opus"` (else `[queue] worker`), `--after q…[,q…]`
(builds on those items; starts from the branch of the one unmerged dependency),
`--after-mode checks` (start once dependencies pass their checks instead of once
they're accepted; for chains meant to keep moving unattended), `--done-when "…"`.

A spec file can carry front matter too:

```markdown
---
title: Sort search results by updated_at
worker: claude --model sonnet
timeout: 2h          # the worker is stopped after this, and the item goes to review
budget_usd: 10       # likewise once its cost crosses this
sandbox: false       # only when it truly needs the host (sandboxed is the default)
review_by: claude --model opus   # who reviews it once checks pass (default: another model)
review: suggest      # suggest (default) | send_back | accept | off: the person's call
---
<the spec>
```

`cortland-ctl queue add --file spec.md`.

## Planning: a stack (several phases)

Work with phases is several items in a chain, each with its own checks, review and
branch. Write one file with `stack: true` and one `##` section per phase; each phase
builds on the one before it. A phase can override `worker`, `done_when`, `after_mode`,
`timeout`, `budget_usd` or `sandbox` with `key: value` lines right under its heading.

```markdown
---
title: Search sort
stack: true
worker: claude --model opus
---
## Phase 1: sort in the query layer
...spec...
## Phase 2: sort control in the UI
worker: claude --model sonnet
...spec, which can rely on phase 1's work...
```

`cortland-ctl queue add --file plan.md` adds the stack and prints its id (`s…`) and the
items. Each phase's worker is told what the phases before it did (their spec and report).
Order phases so each one leaves the repository working and reviewable.

## Propose, so the person previews it

When you plan work with the person, **propose** the plan instead of adding it:

```sh
cortland-ctl queue propose --file plan.md     # same formats as add: one item, or stack: true
```

Nothing is added. The plan shows at the top of their queue panel as a preview (the
phases, each spec, done-when), where they pick each phase's worker and reviewer, the
review mode, the sandbox, and how hands-off (check each step; the agent reviewer signs
off and they review at the end; or overnight, every phase marked ready), then click
Add. What you write for `worker:` / `review_by:` is shown as "suggested by the agent"
and preselected; recommend models in a line of your own if it helps (e.g. "Opus works,
Neon reviews"). Tell the person it's waiting in the queue panel.

- If they want changes, `<cortland from="the person" kind="proposal_change">` arrives in
  your input with what to change. Revise and `queue propose` again: a newer proposal
  from your pane replaces the older one.
- When they add it, `kind="proposal_added"` tells you the ids; you lead the stack (below).
- `queue add` still works for a quick draft the person asked for directly.

## You'll be asked: the stack's lead

What you add from your pane, you lead: its workers' questions come to you first, since
you know what was decided and why and a fresh worker doesn't. `lead: none` in the front
matter opts out (questions go to the person); `lead: <pane>` names another pane. Keep
your pane open while the stack runs; once it closes, or if you don't answer within
`[queue] lead_timeout` (10 minutes by default), questions go to the person.

A question arrives in your input as `<cortland from="tk3f9.1 q7k2m" … queue="q7k2m"
kind="question">` with the item, its spec's title and the whole question. Reply once,
from this pane:

```sh
cortland-ctl queue answer q7k2m "<the answer>"     # what the plan settles
cortland-ctl queue escalate q7k2m "<why it's the person's>"
```

- **Answer** what the plan and the discussion behind it settle, and what follows from
  how the queue works: the queue never merges; a later phase works on a branch stacked
  on the earlier phases, which hold their work; the worker commits on its own branch and
  never merges, rebases or pushes.
- **Escalate** scope changes, product choices, anything the plan doesn't settle, and
  anything you'd be guessing at. The person gets the question with your note.
- Don't fix the worker's code or start other agents to answer; don't answer from a
  guess. Every answer is logged and shown on the item, and the person can overrule it
  (the worker gets their correction).
- Questions about prompts, sandbox denials and usage limits never come to you: they're
  the person's.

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

**Ask or add a fix item?**

- Something unclear in your spec, or a bug outside your item that **blocks** you:
  `cortland-ctl ask "<question>"`. The item shows as blocked until it's answered: by the
  stack's lead (the agent that planned it, `from="lead"`) when it has one, else the
  person. The answer arrives in your input. A "Correction from the person, overruling the
  lead" replaces the lead's answer: follow it.
- A bug outside your item that **doesn't block** you (often in a phase you build on):
  don't fix it in your branch, which would mix unreviewed changes into your diff. Add a
  fix item and carry on:

  ```sh
  cortland-ctl queue add --fix-of <id of the item whose work has the bug> \
      "<what's wrong, where, and how to tell it's fixed>"
  ```

  It's a draft at the end of that item's stack, for the person to mark ready. Mention
  it in your report.
- **The sandbox denies something** you need (a read-only file system, permission
  denied, no network, a path that isn't there): don't work around it. Ask with the
  reason first: `cortland-ctl ask "sandbox denied: <the path or command, and why you
  need it>"`. The person can allow that path for this item or run it unsandboxed.
- Stopped at a prompt you can't answer yourself: the item shows as blocked on it, and
  the person answers in your pane.
- Told to stop because your base changed (a dependency was retried or dropped): stop;
  don't commit more.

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

- `follow_ups` when it passes but something is left; `send_back` when it doesn't do
  what the spec asks yet. `needs_you` only for what isn't yours: a change of scope, a
  product choice, something you can't judge, or a change to the interface you can't
  see (no screenshots of it in the item's evidence folder, which your brief names; you
  can read it, not change it).
- Don't `cortland-ctl report` or `ask`: a question counts as `needs_you`.
