# Queue (experimental)

Status: plan. Branch `queue-experiment`, a long-lived worktree for testing.
Everything sits behind `[queue] enabled = true` and ships in no release until
it has proved itself. Work list: [queue-todo.md](queue-todo.md).

## What it is

A per-repository backlog of specs. Each spec waits its turn, then Cortland
turns it into a task with one worker in its own worktree. When the worker
reports, Cortland runs the repo's checks, and the item waits for you to
accept it. A queue never merges, pushes or accepts anything by itself.

It sits on top of what exists: tasks (`taskboard`), workers (`task_spawn`),
worktrees (`pane_split --worktree`) and checks (`verify`). The new piece is
the **runner**: Cortland acts as the task's lead, so no agent has to sit in a
pane supervising.

Overnight runs are a later addition: a time window on the runner (phase 5).

## Queue items

One file per item: `<repo>/.cortland/queue/<id>.md`. Ids are `q` plus four
characters (same alphabet as task ids). The file is Markdown with front
matter, so you or an agent can write and edit it in the editor pane:

```markdown
---
title: Sort search results by updated_at
state: ready            # see States
worker: claude --model opus
after: [q7k2m]          # optional: items this builds on
after_mode: accept      # accept (default) | checks
stack: s9qd2            # set when the item belongs to a stack
done_when: verify       # default; or a sentence the worker reports against
timeout: 2h             # phase 4
budget_usd: 10          # phase 4
---
<the spec, verbatim: what to build, files it may touch, what not to touch,
how to tell it's done, what to do if stuck>
```

Cortland adds fields as the item runs: `task`, `worker_id`, `branch`, `base`
(branch it started from), `worktree`, `started`, `reported`, `checks`,
`fixes` (follow-up fix items) and `fix_of` (on a fix item). The spec body
never changes once the item is running. If a spec turns out wrong, you edit
it and use `retry`.

Unlike `.cortland/tasks/`, the queue folder is **not** gitignored by default.
Specs are worth keeping, and committing them is your choice.

## Creating items

All four ways end up as the same file. Every new item is a **draft**, except
`queue add --ready` run by you.

1. **Terminal:** `cortland-ctl queue add "<spec>"` or `--file spec.md`, with
   `--title`, `--after`, `--worker`, `--ready`. Prints the new id.
2. **Panel / palette:** "+ Add" in the Queue panel, or "Queue: Add item" in
   the command palette, opens a new spec from a template in the editor pane,
   with the current repo already filled in. Saving creates the draft.
3. **A planning agent:** with the `cortland-queue` skill, an agent turns what
   you've decided into a spec and runs `queue add`. Items added from agent
   (restricted) panes are always drafts, even with `--ready`. A planning
   agent can fill the queue, but it can't start anything.
4. **By hand:** drop any `.md` into `.cortland/queue/`. Cortland watches the
   folder. A file whose name isn't an id gets an id, is renamed to `<id>.md`,
   and becomes a draft if it has no `state`.

## Dependencies

`after: [q7k2m]` means this item builds on q7k2m's work. That decides two
things: when it starts, and what branch it starts from.

**When it starts** (`after_mode`):
- `accept` (default): once you accept every item it's after. Safe, because
  it builds only on work you've approved, and you can still send a phase back
  before anything sits on top of it.
- `checks`: once every item it's after passes its checks (reaches review).
  Use this for chains that should keep moving with nobody around (overnight).
  The risk is that more bugs get found after something is already built on
  top (see "When a phase surfaces a bug").

**What it starts from** (the `base`):
- All dependencies merged into the default branch: start from the default
  branch head.
- Exactly one dependency unmerged: start from that item's branch (stacking).
  The new branch holds the dependency's commits plus its own.
- Two or more unmerged: the item waits, with "merge q… or q… first" in the
  panel. Combining branches automatically would mean resolving conflicts
  with nobody watching, so v1 doesn't do it.

**Handoff:** the worker's brief names each dependency (id, title, file path)
and says to read its spec and report first, so it knows what already exists.

**Stale:** if a dependency is retried or dropped after this item has started
on its branch (running, checking, blocked or review), this item becomes
`stale` ("base changed"). You retry it on
the new base or drop it. Nothing is rebased automatically.

**Review of a stacked item** shows only its own changes on top of its base,
not the dependency's again. You merge in order.

## Stacks

A piece of work with several phases is **several items in a chain**, shown
together as a stack. It isn't one big item. Each phase gets its own checks,
review and branch, so you get a checkpoint after every phase and a failure
points at one phase.

Create one from a single file with `stack: true` and one `##` section per
phase:

```markdown
---
title: Queue feature
stack: true
worker: claude --model opus   # default for every phase; a phase may override
---
## Phase 1: file format and state core
...
## Phase 2: runner and CLI
...
## Phase 3: panel
...
```

`queue add --file plan.md` (or dropping the file in) splits it into one item
per section. All of them get `stack: s9qd2`, and each is `after` the one
before. Ids for stacks are `s` plus four characters. The panel shows the
stack as one indented group with progress ("1 of 3 done"). You still review
and accept each phase on its own. A small `stacks/<id>.md` file records the
stack's title and its order. Items can be added to the end later, which is
how fix items join.

## When a phase surfaces a bug

The rule: **fix in place while nothing is built on top yet. Once something
is, fix on top.**

1. **You find it reviewing phase 1, before accepting.** Use **Send back**:
   your feedback goes to phase 1's worker, which is still in its pane with all
   its context. The item returns to `running`, the worker fixes it, reports,
   checks run, and the item is back in review. With `after_mode: accept`,
   phase 2 hasn't started, so nothing else is affected. (Send back is
   different from Retry, which throws the work away and starts fresh.)
2. **Phase 2's worker finds a bug in phase 1's code.** That's outside its
   part, so it doesn't fix it quietly (its diff would fill up with unreviewed
   phase-1 changes):
   - The bug blocks its work: it asks with `cortland-ctl ask`. The item
     becomes `blocked`, and you answer "fix it in your branch" or "wait".
   - The bug doesn't block it: it runs `cortland-ctl queue add --fix-of <id>`
     and carries on. That creates a draft fix item at the end of the item's
     stack, after its last item. With no stack the fix stands alone, after
     the item it fixes, so it builds on that item's branch.
3. **You find it after phase 1 was accepted and phase 2 is built on it.**
   Don't slide a fix underneath phase 2, because that means rebasing a branch
   an agent is working on. Add a fix item (Panel: "Add fix" on phase 1, or
   `queue add --fix-of q7k2m`). It goes at the end of the stack, built on the
   newest branch. Phase 1 shows "follow-up fix: q8wn3", and merging the stack
   in order takes the fix with it.

## States

```
draft ──ready──▶ ready ──(slot free, deps met)──▶ running
running ──worker reports──▶ checking ──pass──▶ review ──accept──▶ done
                                    └─fail──▶ running (failure sent back, max 1 automatic round)
                                              └─fails again──▶ review (marked failing)
review ──send back (your feedback)──▶ running
review | blocked | stale ──retry──▶ ready (fresh worktree, spec possibly edited)
running ──worker asks / stuck at a prompt──▶ blocked ──you answer──▶ running
running ──worker exits / times out──▶ review (with reason)
running | checking | blocked | review ──dependency retried or dropped──▶ stale
any ──drop──▶ dropped
```

- **Review gate:** passing checks only gets an item to `review`. Only you
  move it to `done`. Done means accepted, and it doesn't merge. Merging
  stays an ordinary git step (the Changes panel already has one for a
  worktree).
- **No checks configured:** an item can't be marked ready unless its
  `done_when` is a sentence. In that case review shows the worker's report
  and no check result, and the panel warns that this repo has no checks.
- **Send back count:** there's no limit, because you're the one sending.
  The automatic round on failed checks is limited to one.

## The runner

Lives in the window process for phases 1–4 (beside `Automation`), and moves
to `cortlandd` in phase 5 so the queue keeps running with no window open.

- One runner per repository, started by `cortland-ctl queue start` or the
  panel. It's off by default and stays off across restarts until phase 5.
- **Concurrency:** `[queue] max_running = 2` (per repo). Capped by the
  16-pane tab limit.
- **Where workers live:** one tab per repo named `Queue · <repo>`, one pane
  per running item, split automatically. You can click in and watch any time.
  A worker's pane stays open through review so Send back reaches the same
  session. It closes on accept, drop or retry.
- **Cortland as lead:** the task's `leadPane` is the sentinel `queue:<repo>`
  instead of a pane id. Mail "to the lead" goes to the runner:
  - `report` → `checking`, run `verify` in the worker's worktree.
  - `question` → `blocked`, question shown in the panel and the agent inbox,
    plus a desktop notification. Your answer goes back with `send`.
  - `exit` → `review` with the last lines of output.
  - `agent_state ready` (stuck at an approval prompt) → `blocked`, with
    "waiting on a prompt in pane N".
- **Picking the next item:** the first ready item, in panel order, whose
  dependencies are met and whose base can be decided. Dragging to reorder
  writes an `order:` field. No priority system in v1.
- **Worktree:** branch `queue/<id>-<slug>` from its base (see Dependencies),
  created through the same path as `pane_split --worktree`, so sandbox rules
  apply unchanged.

## cortland-ctl

```
cortland-ctl queue add "<spec>" | --file spec.md  [--title T] [--after q…] [--after-mode accept|checks]
                                                  [--worker CMD] [--ready] [--fix-of q…]
cortland-ctl queue list [--state S] [--stack s…] [--json]
cortland-ctl queue show <id>
cortland-ctl queue ready <id|stack>        # draft → ready      (not from agent panes)
cortland-ctl queue accept <id>             # review → done      (not from agent panes)
cortland-ctl queue send-back <id> "<feedback>"                  (not from agent panes)
cortland-ctl queue retry <id>              # review|blocked|stale → ready
cortland-ctl queue drop <id|stack> [--remove-worktree]
cortland-ctl queue start | stop | status
```

The protocol actions (`queue_add`, `queue_list`, …) go into `docs/protocol.md`
so the Mac app can implement the same wire format later. File format and
actions stay identical across both. Mac parity isn't part of this
experiment.

A `cortland-queue` skill (like `cortland-panes`) teaches a planning agent to
write good specs and stacks and `queue add` them as drafts, and teaches a
worker when to ask and when to add a fix item.

## Queue panel: the tracks view

**Approved design:** the clickable mock at
https://claude.ai/artifact/33Mqj3RX37fQ9bdjgnDym1 (Catppuccin colours, taken
from the Omarchy theme). Build to that mock. It replaces the list layout
sketched below where they differ.

- **Needs you** strip at the top: review and blocked items as a few large
  cards with their actions (Accept, Send back, Diff / Answer).
- **Tracks:** one quiet line per stack, with stations for items. A filled
  green dot is done, a ring is review or blocked, a pulsing blue dot is
  running, a hollow dot is waiting or ready, and a dashed dot is draft. A fix
  item branches off the station it fixes on a dashed spur. Each track's
  header has a progress bar. Loose items get their own row.
- **Detail drawer** slides in from the right (no modal): id, stack, status,
  worker, branch, base, after, spec, report, checks, and actions by state
  (feedback box for Send back, answer box for Blocked).
- No boxes or gridlines on the tracks. The accent colour appears only on
  what needs you. Small motion: running pulses, the drawer slides.
- The same component in the sidebar at narrow width (tracks shrink to one
  line per stack) and full width as a pane.

Earlier list layout, kept for its action list:

A sidebar panel (QML, next to Agents) for the focused pane's repo:

- Sections by state: **Review** first (that's where your attention goes),
  then Blocked, Stale, Running, Ready, Draft, then collapsed Done/Dropped.
  Stacks show as an indented group inside the section of their current
  phase, with progress.
- Row: title, worker model, elapsed time, check status, base ("on q7k2m"),
  follow-up fixes.
- Actions by state:
  - Draft: Edit (opens file), Ready, Drop.
  - Running: Go to pane.
  - Blocked: the question inline with an answer field, Go to pane.
  - Review: Open diff (Changes panel on the worktree, against its base),
    Check output, Accept, Send back, Add fix, Retry, Drop.
  - Stale: Retry, Drop.
- Header: runner on/off, `n running / max`, "+ Add" (opens a spec from a
  template).

## Phases

1. **File and state core.** Pure code with unit tests, no UI and no runner:
   item and stack files, ids, the state machine, dependency, base and
   pick-next rules.
2. **Runner and CLI.** Cortland-as-lead, `queue_*` actions, `cortland-ctl
   queue`, verify on report, the Queue tab, stacking bases, Send back. Dogfood
   by queueing small Cortland fixes from the terminal.
3. **Panel.** The QML panel, the palette command, the folder watcher for
   dropped files.
4. **Blocked flow and limits.** Questions in the inbox and notifications,
   the one automatic feedback round, fix items, stale detection, `timeout`,
   `budget_usd`, the `cortland-queue` skill.
5. **Unattended.** Runner in `cortlandd`, `[queue] window = "23:00-06:00"`,
   a policy for prompts nobody is awake to answer (block and move on), and a
   "Last night" summary in the panel.

6. **Trustworthy checks (to sort out later).** Ideas taken from Shopify's
   agent "factory" for the Rust storefront rewrite
   (https://shopify.engineering/rust), not yet decided or ordered:
   - Declared files: `touch:` / `dont_touch:` patterns in the spec. A diff
     outside them can't pass checks, and the runner won't run two items with
     overlapping patterns at once (it shows "waits: overlaps q…").
   - A failing test as done-when: `done_when: test <name>` must fail on the
     base and pass after the report, with the test file unchanged by the
     worker. Plus a "test first" stack template (write the failing test,
     you accept it, then make it pass).
   - Tests not weakened: deleted or changed existing tests, or new skips,
     block the item unless its spec allows it.
   - "Find work" items whose output is draft items (from TO-CHECK.md, from
     running the dev build, from failing CI).
   - Show how long checks take, per item and per queue.

Each phase ends usable on its own. Phase 2 alone already lets you queue
work from a planning session and come back to branches with passing checks.

## Trying it

```sh
cd ~/Repos/cortland-linux.worktrees/queue-experiment
bin/build
CORTLAND_SOCKET_PATH=$XDG_RUNTIME_DIR/cortland-dev.sock build/cortland
```

The dev build gets its own socket and daemon, so the installed Cortland is
untouched. Point it at a throwaway repo with a `.cortland/verify.toml` first.

## How it will be used first

Daytime: queue things up, go do something else, come back to review. Not
overnight yet. Phase 5 (unattended) stays in the plan but is the lowest
priority, and may wait until daytime use has proved the queue.

## Decisions (2026-12-09)

- **Usage limits:** when a worker hits a rate limit, the runner pauses
  (starts nothing new) and says why in the panel header. You resume it.
  If this turns out to be a real constraint, revisit: more capacity, spreading
  items across providers, or a resume-after time.
- **Worktree cleanup:** on accept, if the item's worktree is clean (no
  uncommitted or untracked files), Cortland removes the worktree folder. The
  branch stays, so nothing is lost. A dirty worktree is left alone and the
  drawer says so. Drop keeps its `--remove-worktree` choice.
- **Sandboxed panes:** queue workers run sandboxed by default. The risk is
  that the sandbox denies something and nobody is there to see it. So a
  sandbox denial must never fail silently: the item goes to `blocked` with
  "sandbox denied: <what>", and you either allow it for that item or re-run
  it unsandboxed. An item can set `sandbox: false`. Revisit the default
  after some real use.
- **Base branch drift:** review shows "behind main by N". Nothing is ever
  rebased automatically.
- **Stacks:** a fresh worker per phase, with the handoff note.
