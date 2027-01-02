# Queue

The work queue is on by default (`[queue] enabled = true`). To turn it off,
uncheck **Preferences > Agents > Work queue** (it writes `[queue] enabled = false`
in `config.toml`). Changes take effect at once, with no restart: when off, the
queue panel hides from the sidebar and queue requests (`cortland-ctl queue …`)
fail with `"The queue is off: turn it on in Preferences > Agents > Work queue"`.

## What it is

A per-repository backlog of specs. Each spec waits its turn, then Cortland
turns it into a task with one worker in its own worktree. When the worker
reports, Cortland runs the repo's checks, and the item waits for you to
accept it. A queue never merges, pushes or accepts anything by itself.

Use it for tracked, isolated, asynchronous work: own worktree and branch,
stacked phases. For a quick one-off in the current checkout that the agent in
front of you supervises, use the `delegate` skill instead.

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
after_mode: accept      # accept (default) | checks | merged
paths: [src/search/, docs/search.md]   # optional: what it plans to change (Overlapping work)
stack: s9qd2            # set when the item belongs to a stack
done_when: verify       # default; or a sentence the worker reports against
timeout: 2h             # phase 4
budget_usd: 10          # phase 4
review_by: claude --model sonnet   # optional: who reviews it (The reviewer)
review: suggest         # optional: suggest | send_back | accept | off
weakened_tests: allow   # optional: an agent may accept weakened tests (Weakened tests)
lead: none              # optional: who answers its worker's questions (The lead)
---
<the spec, verbatim: what to build, files it may touch, what not to touch,
how to tell it's done, what to do if stuck>
```

Cortland adds fields as the item runs: `task`, `worker_id`, `branch`, `base`
(branch it started from), `worktree`, `started`, `reported`, `checks`,
`fixes` (follow-up fix items) and `fix_of` (on a fix item, with `tests`, the
failing tests it's for, when given). The spec body never changes once the item
is running. If a spec turns out wrong, you edit it and use `retry`.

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
3. **A planning agent:** with the `cortland-queue` skill, an agent plans the
   work with you and proposes it (Plan work with an agent, below); it can
   also run `queue add` directly. Items added from agent
   (restricted) panes are always drafts, even with `--ready`. A planning
   agent can fill the queue, but it can't start anything, nor widen what
   runs once you do: from an agent's pane (sandboxed, a task's worker or
   reviewer, or running an agent), `queue add` leaves out `worker:` and
   `--worker`, `review_by:`, `review: accept` and `review: off` (`suggest`
   and `send_back` stay), `weakened_tests:`, `sandbox: false` and `sandbox_allow:`, and every
   field Cortland sets as an item runs (`task`, `branch`, `worktree`,
   `verdict`, `fixes`, `fix_of`, …), for each phase of a stack plan too. The
   item runs sandboxed with `[queue]`'s worker and reviewer, and the reply's
   `note` says what was left out. Items you add (the terminal, the panel, a
   dropped file) keep them all; the drawer shows an item's own `sandbox`,
   `sandbox_allow`, `review_by`, `review` and `weakened_tests` when it sets them, so Mark ready
   isn't blind to them.
4. **By hand:** drop any `.md` into `.cortland/queue/`. Cortland watches the
   folder. A file whose name isn't an id gets an id, is renamed to `<id>.md`,
   and is always a draft, even if it says `state: ready`: mark it ready
   yourself.

   **Trust.** `.cortland/queue/` isn't gitignored, so an item file can arrive
   with a clone, a pull or a checked-out branch, or be written straight to
   disk. Front matter that widens what runs (`sandbox: false`,
   `sandbox_allow`, `worker`, `review_by`, `review: accept` / `off`, or
   `weakened_tests: allow`) runs
   only as you approved it. Marking it ready, adding it ready yourself
   (`queue add --ready`, or Add on a proposal), Allow and Retry record your
   approval of those fields as they are then, per repository and item (a hash
   in `$XDG_STATE_HOME/cortland/queue-trust.json`). An item whose fields
   don't match what you approved (one that came ready from a pull, or one
   edited since) goes back to a draft instead of starting, its reason naming
   the fields; check them in its details and Mark ready. Its review likewise:
   with `review_by` or `review` edited after it started, no reviewer runs and
   it's yours. A `sandbox_allow` path that is, or links to, `/` or your home
   is refused.

   **Grok needs the sandbox off.** Cortland's sandbox doesn't carry Grok's
   login yet. So an item whose sandbox is on can't be marked ready (or
   retried) while its worker or reviewer, its own or `[queue]`'s, runs
   `grok`: "Grok can't run in Cortland's sandbox yet: turn off this item's
   sandbox, or choose another agent". One that is ready already goes back to a
   draft with that reason instead of starting, and its gone worker isn't
   resumed. If only the reviewer became Grok once the item was running, no
   reviewer starts and it's yours, saying why. Cortland never turns a sandbox
   off by itself. With `sandbox: false`, Grok works, asks, reports and reviews
   like any other agent.

## Which queue

Each repository has one queue, in its main checkout's `.cortland/queue/`.
`cortland-ctl queue …` uses the repository its folder is in, and a git
worktree's is its main checkout's, so a pane in any worktree adds to (and
proposes into) the same queue as the main checkout. `--repo <path>`
(anywhere after `queue`) names the repository instead; it gives an agent no
reach it didn't have, since `cd <path>` does the same.

A pane outside any repository gets an error naming the folder it tried:
"No queue for this pane: its folder, ~/notes, isn't in a git repository (nor
a worktree of one). Ask the person which repository's queue it goes in, then
run the command again with --repo <that repository>". The skill tells the
agent to do just that: ask, then `--repo`.

A sandboxed pane is pinned to its own repository, as before: `--repo`
naming any other is refused ("A sandboxed pane can only use its own
repository's queue (…), not …"), never followed. Its repository is found
without running git, and without trusting a pointer the sandbox can write:
a worktree reaches its main checkout's queue only when the main checkout,
outside the sandbox, confirms the link (its `.git/worktrees/<name>/gitdir`
names the worktree's `.git`). A `.git` file the sandbox rewrote to point at
another repository, or a `.git` link, gets "No queue for this sandboxed
pane: …", and the agent tells the person.

### Every repository

`cortlandd` keeps a list of the repositories with open work, so one place can
show them all: `queue_overview`, and `cortland-ctl queue list --all` (text, or
`--json`). Each has its name, folder, runner, how many things need you, and its
open items: stack and phase, state, the current step and its times, what it
needs from you, and its PR as last known.

- **On the list** once an item is added or proposed there, or its queue is
  read (a pane in it, the panel) and something is open: an item not accepted
  or dropped, a proposed plan, accepted work that waits for you (Stack ready,
  Ready for PR), or an open PR the queue made. It goes when none of that is
  left. The list is
  `$XDG_STATE_HOME/cortland/queue-roots.json`, for each `cortlandd` (its
  socket); a second one has its own. The first time, it starts with the
  repositories in `queue-runners.json`.
- **It starts no work.** A runner starts only as "Across restarts" says, and a
  repository that's only listed gets no reviews or checks: its queue folder is
  watched, and while it has a PR open, that PR.
- **Its open PRs** are followed as "While a PR is open" says for any queue, no
  more often, and only while one is open. Repositories take turns: when several
  are due at once (a restart, a window coming to the front), one starts every 2
  seconds. What you click goes at once.
- **When a PR can't be asked about** (offline, `gh` signed out), its last known
  status is kept, over a restart too, with when that was so.
- **Needs you** is the rail's badge's count, from the same function
  (`queue::needsYou`).
- **It's cheap.** A repository is read again when something changed in it, that
  one alone, and the answer comes from what was read: no git, no `gh`. What
  git and GitHub say of accepted work and PRs is looked at apart, in the
  background and without the network, when work is accepted, a branch moves in a queue
  that's in use, a fix's agent commits, a PR lookup finds something new, or
  `cortlandd` has just started; it's kept in the list. So
  work merged by hand in a repository nobody has open counts until its queue
  is next used.
- **A folder that's gone** (deleted or moved) is forgotten. One that can't be
  read is left out until it can, and so doesn't hold up the others.
- **Same folder name:** `label` has as much of the path as tells them apart
  ("work/api", "home/api").
- **Agents:** a sandboxed pane is refused, as it has only its own repository's
  queue; so are queue workers, reviewers and a fix's agent.

### Every repository on one page

Full width, the queue is one page for every repository with open work. The
sidebar shows the focused pane's.

    Queue                           4 running · 3 need you   Fold all

    NEEDS YOU
    [orchard-api · Review ]  [orchard-api · Blocked]  [cortland · PR #37   ]
    [Search sort          ]  [Export as CSV        ]  [CI failed           ]
    [Accept  Send back    ]  [Answer…  Open        ]  [Fix with an agent   ]

    cortland                      Pause runner  2 running · max 4  + Add
      Loose items   ● Queue drawer timeline   ● Sign-in message   ○ …
    orchard-api                   Pause runner  0 running · max 4  + Add
      Search sort   ●────○────○
      Loose items   ● Export as CSV

    PAST RUNS

- **Proposed plans, then Needs you:** every repository's cards in one grid,
  each with its repository's name first. Those that need you come first, then
  PRs that are open; within those, by repository in the page's order.
- **A section for each repository:** its runner and + Add, what stops things
  there (paused, no checks, files that couldn't be read), its tracks and its
  loose items. Dragging reorders within one repository.
- **Panels:** with two or more repositories each section is a rounded panel in
  the theme's `surface0`, folded or not, headed by a folder and the name as the
  folder is written. A long name is cut short beside the runner and + Add; its
  tooltip has the whole path. The cards, the legend and Past runs are on the
  page itself. With one repository there's no panel.
- **Folding:** a click on a repository's name, or its chevron, folds it to
  compact rows (below). **Fold all**, with two or more repositories, folds
  every one, and is **Open all** once all are.
- **The order:** the repository the page was opened for, even with nothing
  open, then the others with open work by name. Work starting or ending
  doesn't reorder them. Two with the same folder name are told apart
  (`queue::repoLabels`).
- **Past runs** are one list, newest first, folded until you open it.
- **Nothing open anywhere:** the empty queue's message, for the repository the
  page was opened for.
- **One page in a window:** opening the queue again shows the page that's open,
  with that repository first now. A click on a notification about an item opens
  the item there, in its own repository, and leaves the order as it is.
- **Everything goes to the item's own repository.** Each has a view and a
  `QueueModel` of its own, whose folder never changes (`QueuePage.qml`), so an
  answer that comes late can't land in another's. Nothing on the page follows
  the focused pane.
- **An update moves nothing.** What's shown changes one piece at a time, so the
  scroll position, an open drawer and an answer being typed stay.
- **A repository is read only while the page shows.** One that's slow or can't
  be read says so in its own section, and the others go on. One that already
  couldn't be read when the page opened isn't in `queue_overview`, so it has no
  section until it can be, unless the page was opened for it.
- **The sidebar's last line** says how many things need you elsewhere, "1 needs
  you in another repo" or "3 need you in other repos", and opens the page. It's
  the badge's count less this repository's, and gone at 0.
- **The rail's badge** counts every repository, whichever the sidebar shows.
- **A remote window** has one repository on the page and no line in the
  sidebar: the other queues are this machine's.

#### A folded repository

    > cortland   2 running            Work    Checks   Review   Accept    PR
      Queue drawer timeline            ●───────◉────────○────────○────────○
      Running the checks · 4m
      Sign-in message                  ◉───────○────────○────────○────────○
      Fixing what the reviewer found · round 3
      Search sort   2 of 3             ●───────●────────●────────◉────────○
      Waiting for your review · checks pass
      1 draft

- **It hides nothing that needs you:** the cards at the top stay, as does what
  stops its runner. Its runner button, + Add and the no-checks note are away
  with its tracks.
- **A row** is a loose item, a stack with the phase it's at (the first that
  waits for you, else the first open), or accepted work that has a card. Its
  status is its station's; a card's is the card's ("Ready for PR", "PR #37
  open"). Its fixes are one line, as in the sidebar. A click opens the drawer.
- **The steps** come from the item's state (`queue::workStep`), not its words.
  Those done are filled; the one it's at has the item's own dot:

  | Step | The item is |
  |---|---|
  | none | a draft, ready, or waiting |
  | Work | running (sent back too), blocked, stale, or in review because its run was cut short: at its time limit, or its worker left without a report |
  | Checks | checking |
  | Review | with the reviewer agent, or its verdict is with the lead |
  | Accept | waiting for your decision |
  | PR | accepted, with a PR or without |

- **Drafts** are one line: how many loose items and stacks have nothing but
  drafts. A stack that has started has a row, also when its next phase is a
  draft.
- **Open is the default.** Which are folded is kept by repository in
  `$XDG_STATE_HOME/cortland/queue-folded.json`, beside the window's session, so
  it's there whether or not tabs are restored.
- **Narrow,** the steps are under each row's title and status.

## "Add it to my queue"

The usual way in. Something worth doing comes up while talking to an agent,
in any pane, and the person says "add it to my queue" (or "queue this"). The
cortland-queue skill gives the agent a short path, short because the
discussion already answered most of the planning questions:

1. it drafts from the conversation: title, spec, done when, one item or a
   few phases;
2. it asks only what the discussion didn't settle, usually one to three
   quick questions, each with its proposed answer (start from main or on top
   of q…? check each step, agent signs off, or overnight? this worker,
   OK?), none if nothing is open. It leaves the reviewer to the person's
   default unless they name one;
3. it runs `queue propose` and points the person at the preview in the
   queue panel, where they choose workers, reviewer and how hands-off, then
   Add.

The skill asks in plain text, with no tool-specific forms, so it reads the
same in Claude, Codex, Antigravity and Pi panes; Cortland installs it for
each of them with its integration (Preferences > Agents). An agent without
the integration has no skill: the queue panel names such agents under its
"ask an agent in any pane" line, with an Install button.

## Plan work with an agent

The empty queue panel's primary action is **Plan work with an agent** (+ Add
item stays, below it). It opens a new tab with an agent in the queue's
repository: `[queue] worker`'s command (claude when unset), the same default
a queue item without `worker:` runs and the preview's "default" choice. Its
first prompt is a short brief (`queue::planBrief`): plan work for this
repository's queue with the cortland-queue skill, start by asking what the
person wants done, then read the code and `queue propose`.

The skill makes planning agent-led, not a form. The agent reads the code and
proposes; it asks only what's the person's, each with a line on why it
matters, and its own proposed answer:

- the goal, and what "done" looks like;
- one change or several steps (it proposes the split and says why);
- where it starts: main, or on top of unfinished work (`after:`);
- how hands-off: check each step, agent signs off, or overnight (below);
- which models, with a recommendation and its trade-off.

A small request gets one proposed item and "Add it?", not an interview. The
first time it uses item, stack, phase or track with the person it explains
the word in a line; the panel shows the same lines on hover (the Tracks
heading, Loose items, a track's phase count, the preview's header and phase
headings). Planning always ends with `queue propose`, never `queue add`, and
the agent tells the person the preview is waiting in the queue panel.

## Proposed plans

An agent's `queue add` puts drafts straight in, with the fields that are yours
left out (above). A planning agent can instead **propose** the plan, so you see
it whole and choose those fields before anything lands:

```sh
cortland-ctl queue propose --file plan.md     # or - for stdin; one item or stack: true
```

- `propose` works from an agent's pane. It checks the plan as `queue add`
  would (the same errors), then keeps it as a **proposal** in
  `.cortland/queue/proposals/<id>.json` (ids are `p` plus four characters):
  not an item, nothing runnable. It records the proposing pane and replies
  with the proposal's id. A newer proposal from the same pane replaces its
  older one, so an agent revising its plan just proposes again.
- **The preview** sits at the top of the queue panel, above Needs you: the
  plan's title and intro, its phases on a track (the tracks' own stations),
  each phase's spec rendered and its done-when, and the worker and reviewer
  each phase will get. Those are yours to set, so here they're one-click
  choices: `[queue]`'s default, Claude's Opus and Sonnet, Codex and Neon (the
  ones installed), and what the plan names, marked "✦ suggested by the
  agent". What the agent wrote for `worker` and `review_by` is preselected
  when it's one of those choices, nothing more: it takes effect only when you
  click Add. A command that isn't one of them (say `sh -c … --model opus`) is
  never preselected and is never shortened: its chip, its tooltip and the
  track's line under each station show the whole command, so it can't pass
  for one of Cortland's, and it runs only if you click it. Grok isn't one of
  the choices yet, as most items are sandboxed. Review mode and
  sandbox (on unless you turn it off) are chosen there too.
- **How hands-off**, one choice that sets several fields at once:
  - *Check each step* (`check`): `review: suggest`, `after_mode: accept`.
  - *Agent signs off, you review at the end* (`signoff`): `review: accept`,
    `after_mode: accept`; you review the stack on its Stack ready card.
  - *Overnight* (`overnight`): `review: accept`, `after_mode: checks`, and
    every phase marked ready on Add; start the runner and come back.
  A phase the plan has at `after_mode: merged` keeps it in every mode (its
  preview says so); only an explicit `--after-mode` changes it.
  The preselected one is `signoff` when `[queue] review = "accept"`, else
  `check`. The review mode can still be changed after picking one.
- **Add** turns the proposal into items exactly as `queue add` from the
  proposing pane would (what an agent may not set stays out), then applies
  your choices to every item. The proposing pane leads the stack (The lead)
  while it's open; once it's closed, Add still works, with no lead. Items are
  drafts unless the mode is overnight. The proposal goes, and the agent's
  pane is told what was added.
- **Change** types "The person wants changes: <what you wrote>" into the
  proposing pane's input; the proposal stays until the agent proposes again.
  It's disabled once that pane is closed.
- **Discard** removes the proposal.

From the terminal, the same as the panel's buttons: `cortland-ctl queue
proposal add <p…> [--mode check|signoff|overnight] [--worker cmd] [--review-by
cmd] [--review mode] [--after-mode accept|checks|merged] [--unsandboxed]`, `queue
proposal change <p…> [text]`, `queue proposal discard <p…>` (not from agent
panes). Without `--worker` / `--review-by`, it takes the plan's suggestion
when it's one of Cortland's choices (as the panel preselects it), else
`[queue]`'s. A suggestion Cortland doesn't list is never taken unasked: that
phase gets `[queue]`'s, and the command says which suggestion it left out. To
run it anyway, name it with `--worker` / `--review-by`.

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
- `merged` (opt in): once every item it's after is accepted **and** the
  default branch has that accepted commit. It never stacks: it starts from
  the default branch, at the commit that was checked. See "Waiting for the
  merge".

**What it starts from** (the `base`), in `accept` and `checks` mode:
- All dependencies merged into the default branch: start from the default
  branch head.
- Exactly one dependency unmerged: start from that item's branch (stacking).
  The new branch holds the dependency's commits plus its own.
- Two or more unmerged: the item waits, with "merge q… or q… first" in the
  panel. Combining branches automatically would mean resolving conflicts
  with nobody watching, so v1 doesn't do it.

- A dependency's branch that isn't at its accepted commit any more (commits
  added, or rewritten): the item waits and says so, as Open PR refuses that
  branch. Move it back (`git branch -f`), or put the new commits in a fix
  item and accept that. The same for a branch that's gone.

**Before it starts** (the launch boundary). An item is picked on its
dependencies and its base as they were then, the base pinned to one commit.
`cortlandd` looks at them again just before it makes the item's branch, and at
the queue's files once more before the worker's pane opens (it may have
waited for its tab): each dependency must be the same run, report and
accepted commit, still meet `after_mode`, and the base must be the same
branch at the same commit. Anything that moved: nothing starts, a branch this
launch had made is removed, the slot is free, and the runner picks again from
how things are now (so a newer base or a newly accepted commit is what the
worker gets). The branch is made at the pinned commit, never at wherever the
branch is by then. A dependency retried or dropped while the pane was opening
leaves the item `stale`, as one that had started. While the runner is on, an
item that waits on a moved branch, or for one of two branches to be merged,
is looked at again every 10 seconds or so.

**Waiting for the merge** (`after_mode: merged`, `queue::landing`). What
counts is the commit you accepted (`accepted_commit`), never a branch's name
or its latest commit, and *your* copy of the default branch, as that's what
the worker starts from. One of two proofs, for every item it's after:
- the default branch contains the accepted commit (a merge or fast-forward);
- for a squash or rebase merge, which leaves no ancestry: the PR recorded for
  its stack (or loose item) was merged into the default branch, its head had
  the accepted commit when it merged, and the default branch contains the
  commit GitHub says merged it.

Without proof it waits, and says why: the PR is open, closed, merged into
another branch or merged at an earlier commit; GitHub couldn't be asked; no
accepted commit is recorded; or it's merged on origin and you haven't pulled.
Squashed by hand, with no PR opened from Cortland, there's no proof: take the
item out of `after`, or change its `after_mode`. Cortland never fetches or
pulls for this. While the runner is on it looks at your default branch every
10 seconds or so, and asks GitHub about the PR at most every 2 minutes.

Use it for work that comes after *another* stack or loose item. Between two
phases of one stack it works only if you merge the first phase yourself:
Stack ready, and its Open PR, wait for every phase. In a stack plan, put
`after_mode: merged` under the first phase's heading, not at the top, where
it would be every phase's.

**Why a ready item waits** is on its station (the start of it) and whole at the
top of its drawer, and in `cortland-ctl queue show` and `queue list` (`waiting`). What won't
clear by itself comes first: every item in `after` that's missing or was
dropped, then a cycle, written out (`qa → qb → qa`). Otherwise it's what it
waits for; in `merged` mode, each item not merged yet with its reason.

**Handoff:** the worker's brief names each dependency (id, title, file path)
and says to read its spec and report first, so it knows what already exists.

**Stale:** if a dependency is retried or dropped after this item has started
on its branch (running, checking, blocked or review), this item becomes
`stale` ("base changed"). You retry it on
the new base or drop it. Nothing is rebased automatically.

**Review of a stacked item** shows only its own changes on top of its base,
not the dependency's again. You merge in order.

### Overlapping work

Two items with no order between them can change the same file. They may still
run together: each has its own worktree, and whichever is merged second may
need an update. Cortland says so; it never holds an item back for it, starts
one, or touches its `after`. Only `after` orders items.

**Planned paths.** `paths` in an item's front matter (a plan's is every
phase's default; a phase's own goes under its heading), or `queue add --paths
a,b`, names the files and folders it plans to change, from the repository's
top folder. A folder covers everything in it. Absolute paths, `..`, the whole
repository and wildcards are refused when the item is added; in a file edited
later, one only makes the item's paths unknown. They aren't a limit: the
worker may touch other files, and the spec still says what it mustn't.

**What's compared** (`queue::overlaps`, src/queueoverlap.cpp), for every open
item: loose items, phases and fixes alike:
- not started: its planned paths;
- at work (running, checking, blocked, stale): its planned paths and what it
  has changed so far, committed on its branch or not yet;
- in review or accepted: what it changed, whatever was planned.

Left out: pairs where one is after the other, directly or through others
(that order is yours, so a stack's phases aren't compared with each other);
dropped items; and accepted work that's merged (as the integration view has
it, squash merges included), or whose branch is deleted and on no open PR.
Fixes of one loose item run one after the other too. Two of them are compared
only while nothing orders them, as a draft and the fix marked ready ahead of it.

**Not known is said.** An item with no planned paths that hasn't started, one
at work without them (more may come), and one whose changes git couldn't read
are named as ones it can't tell about. No line ever says there's no overlap:
only "none found in what's planned and changed so far".

**Where it shows.** When you ask for it; the panel itself has no note about
it. An item's drawer has its planned paths and, under Overlap, each other item
with the paths and what to do: add `after` to run them in order, or merge one
and update the other. `cortland-ctl queue overlap [id]` prints the same for
every open item, or one, and `queue list` and `queue show` have it as
`overlap`. A path without "(planned)" has been changed by both.
A proposed plan's preview shows its planned paths; they're compared once the
plan is added.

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

## Stack ready

Each phase gets its own review, but what lands on main is the stack, so
that's the review that matters. Once a stack's last phase is accepted
(every phase done; dropped ones don't count), one **Stack ready** card leads
Needs you:

- the stack's title, and the **branch for one PR**: the newest accepted
  item's branch in the stack's order, which holds every phase before it,
  with the base it goes onto (the first phase's), "behind main by N" and
  "+N −M" for the whole stack;
- **a line for each phase:** the agent review's verdict, who accepted it
  (agent, lead or you; recorded as `accepted_by` on the item), and how many
  evidence files it has, with the phase's exceptions under it (see "How it
  was verified"; one every phase has, such as no checks in the repo, is said
  once for the stack). Its sign-off and report are in its drawer;
- **the fix items** added to the stack (by the reviewer's follow-ups, a
  worker, or you) with their state;
- **anything left uncommitted:** a phase or fix accepted while its
  worktree still had uncommitted or untracked changes keeps its worktree
  (its drawer's Worktree line says why), and that work isn't on the branch.
  It's one of that phase's exceptions (a fix has its own line, "Fix ·
  <title>: uncommitted changes"), in the warning colour, with where they are
  on hover; click it to open that item's drawer. The card's summary in
  Needs you adds "1 with uncommitted changes". A worktree left for another
  reason (git couldn't remove it) doesn't warn: its work is committed.

**Every fix holds the card back, a draft included.** The card appears once
every phase is accepted and every fix that isn't dropped is accepted too, so
it comes once, when the stack is really finished, not after each phase or
fix. A fix that's a draft nobody marked ready holds it as much as one that's
ready, running, in review or blocked: the stack isn't finished while any of
its fixes is still to be accepted or dropped. Cortland never starts, accepts
or drops a draft for you.

While every phase is accepted and a fix is still open the stack is
**held** (`stacks[].held` in `queue_list`, the same fields as `ready` with
`held: true`). It's never called ready: no Stack ready card, no
`stack_ready` event, and Open PR, Push to PR, Open diff and Dismiss
(`queue_stack_pr`, `queue_stack_diff`, `queue_stack_dismiss`) are refused
with nothing done, from any card or button shown earlier ("Nothing was
done: stack s… isn't ready. Fix q… isn't accepted yet (q…: a draft, Mark
ready or drop it)"). A PR already opened stays as it is. Held by a draft,
the stack has a **Stack not ready** card in Needs you instead: its
progress (each phase's sign-off and evidence, how many fixes are
accepted), its PR if it has one, and each draft fix with its id, title,
what it's a fix of and why it holds the stack, with **Mark ready** (it
runs, and the stack waits for its accept) and **Drop** (a second click
drops it). Held by a fix that's ready, running, in review or blocked,
there's no such card: that fix's own station, or its own Needs you card,
is the next step. The stack's track stays meanwhile, and its integration
view says `in_progress` / `wait` ("Fix q… (title) is a draft, not marked
ready (Mark ready or drop it): it isn't accepted yet (PR #7 will need
it)").

Once the last open fix is accepted, the card comes with that fix's branch
and accepted commit (built on top of every phase), even if you'd
dismissed it for an earlier branch; once it's dropped instead, the card
comes with the newest accepted branch. Either way that's when the one
`stack_ready` event goes out. A fix added after the card appeared (a late
draft) takes the card away again until it's accepted or dropped. A loose
item's card (below) goes by the same rule.

**Checked again at the last moment.** A click may have waited for its turn
on the branch, and asking origin and GitHub takes time. So cortlandd reads
the queue's files again when its turn comes, again right before it pushes,
and again before it creates a PR. A fix added meanwhile, or another accepted
commit, stops it: nothing is pushed, and the reply names the fix. (Only a fix
added during the push itself leaves the branch pushed with no PR, and the
reply says so. Open PR carries on from there once the fix is settled.)

Actions: **Copy branch**; **Open diff**, the whole stack against its base in
a changes pane (on the last item's worktree if it's still there, else a
worktree Cortland makes for the branch); **Open PR**, shown only when `gh` is
installed, pushes the accepted commit to the branch on origin (see
"What a PR publishes" below), then opens the browser on the
branch's open PR, or creates one onto the stack's base first (`gh pr
create`: the stack's title, and a body listing each phase with its review
verdict, who accepted it and its sign-off, then the fix items). The button
says "Opening PR…" meanwhile. A push that fails (no `origin`, rejected)
says why, and nothing is created. Cortland pushes and creates a PR only
when you click Open PR, and never merges.
Once it has, the card says so: the stack file records the PR and the branch
it pushed (`pr_url:`, `pr_branch:`; on a loose item, the item does), and
the card becomes "PR #7 open": the PR (a tap opens it), one line on how it
does, and one filled button, **View PR** unless something needs you ("While
a PR is open" below). Dismiss becomes **Close**. If a fix accepted later moves
the branch, it says "branch changed since" and the button is **Push to
PR**, which updates the same PR and opens it. The PR keeps its own head
branch: Cortland looks the PR up by that branch (`gh pr view`) and checks
it's the recorded PR, open, from origin itself (not a fork) and still onto
the card's base, and that origin's copy of the branch is an ancestor of the
fix's accepted commit; then it fast-forwards that one branch to it, leased
on what origin had when it checked (`pr_pushed:` records the fix's branch,
and the card says the PR is current again). It never pushes the fix under its own name, retargets the
PR or creates another. A failed lookup, a closed or merged PR, another PR
on that branch, a changed base, or commits on origin the fix doesn't have
say why and leave origin as it was. Clicking it again once the PR has the
fix pushes nothing. The card's PR line and its button come from the
stack's integration view: what remains, why, and the one next step (see
"The next step" below); "PR opened" and "branch changed since" are
what a card says without one (an older cortlandd).

**What a PR publishes.** An accept records the commit the branch had then
(`accepted_commit:` on the item: the reviewed commit when the agent
accepts), and only a retry clears it, or you accepting a fix's commits on
top of it ("Fix with an agent" below). Open PR and Push to PR publish that
commit, the card's newest accepted phase or fix, never the branch as it is
later. Before anything is pushed they check, in this repository, that the
branch still points at exactly that commit (commits added under the same
name since, or a rewrite, are refused: "has 2 commit(s) that weren't
accepted … move the branch back (git branch -f …), or put them in a fix
item and accept that"), and that every other accepted phase and fix is in
it. An item accepted before commits were recorded, or whose branch was gone
at the accept, has nothing to show which commit was accepted: Open PR
refuses and says to retry it. After a push, Cortland reads origin's branch
back and records the commit it was confirmed to have and when
(`published_commit:`, `published_at:`, beside `pr_url:` and `pr_branch:`,
which say which PR it is). The card's "PR opened" means that published
commit is the accepted one, so a later accept under the same branch name
still shows Push to PR. When origin's head branch isn't where Cortland
published it (someone else pushed), Push to PR refuses until you've seen
it: `queue_stack_pr` with `preview` checks everything, pushes nothing, and
answers what it would do (`plan`, `commit`, `remote_head`, `foreign_push`);
the push that follows passes back what the preview showed (`expect_remote`,
`expect_commit`), and is refused, with nothing pushed, if origin's head or
the commit to publish changed in between.

Open PR and Push to PR push from the main checkout, whose `pre-push` hook
runs as in a terminal. Where a sandboxed agent works or has worked in that
checkout, one it can change is skipped, by the same rule as for a rebase
("Update onto its base" below), and the result says so: "The hooks in .husky
were skipped." (`hooks_skipped`).

**Before a PR is pushed**, Open PR and Push to PR, their previews too, check
that the accepted commit still merges into the branch the PR goes onto.
They ask origin where that branch is, fetch it if its commit isn't here, and
try the merge with `git merge-tree` (no branch or worktree is touched). In
conflict, nothing is pushed and no PR is made: the request fails with `code:
"conflict"` and the files, the card's headline is `Conflict with main · 2
files`, and its button is **Fix with an agent** (below) until the two merge
again. A check that can't be made (origin doesn't answer) refuses the push
too; a git before 2.38 can't try the merge, so it isn't checked there.

**While a PR is open** its card stays, and cortlandd follows the PR on
GitHub by itself until it's merged: `gh pr view` in the background, with no
agent involved. It asks about once a minute while a check is pending (or
just after a push), about every 5 minutes otherwise, and at once when a
window comes to the front (unless it asked in the last 15 seconds), on
Refresh, and after a push. When GitHub can't be reached it waits longer each
time, up to half an hour. With no PR open, or no `gh`, it asks nothing. When
one PR is merged, the repository's other open ones are asked about again
right away, and origin's copy of the branch they go onto is fetched
(`refs/remotes/origin/…` only: your own branches stay where they are), so a
conflict that merge made shows at once. The card's one line says:

| line | filled button |
|---|---|
| `CI running` | View PR |
| `All checks passed · Ready to merge` (or what GitHub still holds it for: `GitHub blocks the merge`, `Behind main`, `Draft`) | View PR |
| `Conflict with main · 2 files` | Fix with an agent, or Go to agent while its tab is open |
| `CI failed · app-tests` | Fix with an agent, with Re-run CI beside it; or Go to agent alone while its tab is open |
| `GitHub couldn't find a Linux runner`, `CI was cancelled · app-tests` | Re-run CI |

For a PR GitHub says is behind its base, **Update branch** is beside any of
these buttons.

Checks count only for the accepted commit, or that with its base merged in by
Update branch; until GitHub has caught up with a
push, or with no checks at all, the line is "PR #12 has everything
accepted". The drawer lists every check, with a link to it. Once the PR is
merged into the default branch with everything accepted, the card goes by
itself, recorded as Close records it. Close hides it sooner, and Cortland
stops following that PR. Cortland never merges one.

**A check GitHub stopped** (cancelled, or it couldn't start) says nothing of
the code, so one that ran and failed comes first: `CI failed` counts only
those. When all of the failing checks were stopped, the card says so instead.
For each that is a GitHub Actions job of the PR's own repository, cortlandd
asks GitHub why, once (`actions/jobs/<id>` and its annotations). When no step
ran because no runner took the job, the line is `GitHub couldn't find a Linux
runner` (the system from the job's labels, if they name just one), and under
it "Your tests never started. Nothing is wrong with the code.", or which
others were cancelled. Any other reason, or none GitHub gives, is just `CI was
cancelled`.

**Re-run CI** (`queue_rerun_ci`) is yours to click; Cortland never does it by
itself. It asks origin and GitHub again, then has GitHub run the failed and
cancelled jobs of each such run again (`gh run rerun <run> --failed`).
Nothing is re-run when the PR isn't open or isn't at the accepted commit,
when GitHub Actions didn't run the checks (re-run them where they ran), or
when nothing fails any more. If GitHub refuses, the card keeps why: "Re-run CI
failed: This workflow run cannot be retried". GitHub answers with the old
result for a while after, so for 5 minutes a job it agreed to re-run counts as
running, and the PR is asked about as often as with checks running. It's kept
in memory: after a restart of cortlandd the card goes by GitHub's answer alone.

**Update branch** (`queue_update_branch`) is offered while the PR has
everything accepted and GitHub says it's behind its base (`BEHIND`, which it
says only where the base's rules want branches up to date). It's never the
filled button, and isn't there without `gh`, while the PR is being opened or
updated, or while a fix's agent is open, whose commits couldn't be pushed over
that merge. It asks origin and GitHub again, then has GitHub merge the base
into the PR's branch, as the button on github.com does (`gh api -X PUT
repos/<owner>/<repo>/pulls/<n>/update-branch`). Nothing is updated when the PR
isn't open, isn't at the accepted work or isn't behind any more. If GitHub
refuses, the card keeps why: "Update branch failed: merge conflict between
base and head". Until the merge is there the button reads "Updating branch…"
and the PR is asked about as often as with checks running, for 5 minutes at
most. That's kept in memory, as for Re-run CI.

That merge isn't someone else's push, whoever clicked, here or on github.com:
the PR still has everything accepted (the view says so with `updated_head`),
and the checks on it count. It's told by the commits alone. Going down first
parents from the PR's head to the accepted commit, every commit must have
exactly two parents, the second one in origin's base branch, and exactly the
files git's own merge of the two gives (`git merge-tree`). With one file
changed by hand, a conflict someone settled, a merge of another branch or any
other commit, the card says the PR changed outside Cortland. It says so too
when git can't tell; so that it can, cortlandd fetches the PR's branch and its
base when their commits aren't here (not for a PR from a fork).

**Fix with an agent** (`queue_start_fix`) is for fixing a PR together with
an agent, on the PR's own branch, with no fix item and no second review. The
card and the drawer offer it for a conflict (with or without a PR) and for a
check that ran and failed on GitHub (those GitHub stopped are left out, and
with no other it's refused: re-run CI instead). It looks for the conflict first, as Open PR does
(GitHub runs no checks on a PR with one), then asks GitHub again for the
failed checks. It answers with a worktree on the branch at the accepted
commit (the one the branch is checked out in, else a new one), the `[queue]
worker` command to run there, and its brief: what's wrong (the files in
conflict, or the failed checks and, for up to three GitHub Actions jobs, the
end of the log, at most 60 lines and 4 KB each), to find the cause and say it
before changing code, to commit on the branch, and not to push. Anyone who
can make a check print something can write in that log, so the brief says
it's output to read, not instructions. The panel opens that agent in a new
tab, titled `Fix · <the card's title>`.

After Update branch the fix starts from the PR's head instead: the local
branch is fast-forwarded to it first (`git merge --ff-only`), so Update PR can
push the fix. The brief says the base was merged in on GitHub, those merges
aren't counted as the fix's commits, and merge readiness doesn't take them for
new work. While GitHub is still updating the branch, no fix is started.

It's refused, saying why, while any worktree on the branch has uncommitted
changes, while the PR lacks accepted work (Update PR first), and when
somebody else pushed to the PR's branch: their commits are never built over.
While the fix's agent is open and you haven't accepted its commits, the
button reads **Go to agent** and goes to its tab; a request then answers with
that pane instead of starting another. cortlandd knows the pane from the
moment it starts, by what it was opened to run: a command with the fix's
brief, or, as from the phone, a command line with the brief as an argument in
single quotes. Otherwise it's an agent that has reported from the fix's
worktree, such as one whose conversation was resumed.

Under what it's fixing, the card and the drawer say what that agent is
doing, and for how long (`queue::fixAgentLine`):

    Conflict with main · 1 file
    An agent is fixing it · Running the checks · 4m

| line | when | Go to agent |
|---|---|---|
| `An agent is fixing it · Working` | its hooks say it's at work; with what they say of a tool in place of "Working", as a worker's line has it ("Running tests") | outlined |
| `An agent is fixing it · Running the checks`, `… · Waiting for a checks slot` | its own `cortland-ctl verify` runs, or (with `--wait`) is in line | outlined |
| `The fix's agent is waiting for you` | it asked something, or ended its turn with nothing committed | filled |
| `An agent is open on this fix` | no hook has said what it's doing | filled |

With commits ready the button is Open PR or Update PR, and the line stays while
the agent isn't done: `The fix's agent is still working · Running tests`, or
that it's waiting for you after a question. Once its turn ends there's no line.
The commands it runs are never sent or kept.

cortlandd then watches the branch (a look at its ref every 2 seconds, without
git) and whether the agent's pane is open, until you accept the fix, the card
is gone or the item is retried. Commits on top of the accepted one make the
card say `1 new commit from your fix`, and its button, **Update PR** (**Open
PR** with no PR yet), pushes the commit shown and then records it as accepted,
by you. If the push fails, the old commit stays accepted. Accepting ends the fix: a commit
made on the branch after that, by you or by an agent still open there, isn't
offered as the fix's, and Update PR refuses to publish it. For more, start
another fix. Update PR is refused, with nothing pushed or accepted, when:

- the branch moved since the card showed it;
- the accepted commit isn't in it any more (it was rewritten);
- a worktree on the branch has uncommitted changes;
- origin's branch has commits the fix doesn't have;
- it still conflicts with the branch the PR goes onto.

Only you can start a fix or accept its commits: the fix's own pane counts as
an agent's, whatever runs in it. Nobody reviewed those commits, and the
record says so: the item keeps the commit accepted before them
(`reviewed_commit:`), its history gets "1 commit from a fix you accepted, not
reviewed: <from> to <to>.", its details say "Commits since <from> are from a fix, not reviewed", and the
PR's description says which commits they are (set when the PR is opened;
Update PR doesn't rewrite it). An item that would start from the branch waits
until the fix's commits are accepted.

It replaced Fix conflicts and Repair PR, which each added a fix item. Items
they made (`merge_target:`, the commit to merge in, or `pr_repair:`) still
run, and are accepted and published like any fix.

**Dismiss** hides the card (the stack stays); the stack file records the
branch it was dismissed for (`dismissed:`), so it stays gone after a
restart, until a fix moves the branch. Once the branch is merged into main
the card goes by itself.

**Where Open PR aims.** The card's "onto" is where its PR goes, and
Cortland never aims at a base GitHub doesn't have. The default branch
always counts. Any other base (work started on top of another item's, with
`after:`) must be on `origin` first: the card goes by git's record of it,
and Open PR asks origin itself (`git ls-remote`) before pushing anything.
Another queue item's branch reaches origin only when its own PR is opened
(a stack pushes only its last branch), so until then a stack's card doesn't
offer Open PR and says what it waits for: "Waits for <stack or item title> to
have a PR: this builds on it". A loose item has no card until then (see "A
loose item gets one too" below). Once that PR is open, this one goes onto that
branch (onto the stack's PR branch when the base is a phase before its
last). Once the base has merged into the default branch, the PR goes onto
the default branch and the card says so, adding "Rebase this branch onto
main first" when the base came in as copies (rebased in, not merged), whose
commits would otherwise show up again in this PR. It never falls back to
the default branch on its own: a PR onto main from a branch that carries an
unmerged stack's work would duplicate that stack's PR. When `gh` still
fails, the card shows its first meaningful line, not GraphQL's whole list.

**One at a time per branch.** Open PR, Push to PR and Update onto its base
each change one branch: the PR's head on origin, or the item's branch here.
`cortlandd` runs one of them at a time per repository and branch, whichever
window or command asked (`refEnter`, the heavy checks' gate with a line per
branch). Duplicate requests for a publishing unit get an immediate
`publishing` reply. A different unit targeting that branch waits its turn,
then reads the files and origin again to avoid creating a second PR. Other
branches don't wait, and a wait holds no runner slot. It ends when the one
before it ends, however that went; after 10 minutes it gives up with nothing
done. A client that's gone by its turn is skipped. The line is in memory: a
restart of `cortlandd` holds nothing, and the checks above (the lease, the
commits you were shown) still guard against a push that outlived it.
`queue_status` lists them (`integrating`). While an item is updated onto its
base, nothing starts from its branch, and accept, send back and retry say to
wait; an item starting after it refuses the update. Two PRs onto the same
base don't wait for each other: opening a PR doesn't change its base.

The Changes panel's merge into the main checkout also goes one at a time per
repository, across windows, by a lock file in the git folder
(`cortland-merge.lock`, free again if its holder dies); a second merge waits
up to a minute. A repository on another host has no such lock. A failed merge
aborts only itself, never one somebody else has going there.

**A loose item gets one too.** An item in no stack, once accepted with a
branch, gets the same card as a stack of one, **Ready for PR**: its title,
branch and base, its verdict and sign-off, its fix items (an open fix of it,
a draft included, holds the card back; a done fix moves the branch), and the same Copy
branch, Open diff, Open PR and Dismiss. A loose item added `after:` an
item that's still in an unfinished stack builds on that item's branch, so
it can't have a PR before that stack does (see "Where Open PR aims" above).
Until then there's nothing for you to do, so it has no card: it's under Loose
items as "Accepted · waits for <title> to have a PR: this builds on it", not
in Past runs. The card comes once the base has a PR or has merged. One whose
own PR was merged into a branch other than the default one keeps its card.
Its fix items are the whole chain: a fix of a fix (at any depth) counts
like a fix of the item, open (a draft too) holding the card back, done moving the
branch to the newest accept (the one built on the others, by `fix_of:` and
`after:`), and the card, its actions, its notification and the
integration view all go by the same chain. A fix under a dropped fix is
left out with it: it's built on work that was dropped, so it holds nothing.
While a fix is open the item is **held**, as a stack is (`held` in place of
`ready` on its `stacks[]` entry): no Ready for PR card or `loose_ready` event,
and Open PR, Push to PR, Open diff and Dismiss are refused, naming the fix.
Held by a draft it has a **Not ready for PR** card, with Mark ready and Drop
on each draft and the link to its PR if it has one. That card shows even if
you'd dismissed the one before the draft. Accepted, the fix brings back the
Ready for PR card at its commit, with Open PR or Push to PR; dropped, the
card is as it was before the fix. Once everything accepted is merged no PR is
held back, so a draft fix added then has only its own place under the item.
A fix has no card
of its own; `queue_stack_pr` with a fix's id says whose card it is. Once
the item's PR is open, a fix accepted at any depth shows **Push to PR** on
that one card, which fast-forwards the PR's own head branch to the newest
accepted commit, with every earlier accept in it (see "What a PR
publishes"), and a notification says so.
Dismiss records `pr_dismissed: <branch>` and `pr_dismissed_commit:
<commit>` on the item: the card stays away for that branch at that commit
only, so a fix accepted later (or the same branch accepted again at
another commit) brings it back. An older record without the commit holds
for its branch. The card goes once the branch is merged into the default
branch.

### Integration

`queue_list` and `queue_show` also say where each stack's (and each loose
item's) accepted work stands against origin and its PR: one read-only view
per unit, the same in both (`integration`; `cortland-ctl queue show <id>`
gives its stack's or loose item's view, `cortland-ctl queue integration`
every unit's, in words; see "The next step"). It's
derived on each request from what the queue files recorded (`accepted_commit`,
`published_commit`, `pr_url`, `pr_branch`), git's ancestry in this
repository, and the last answers of `git ls-remote --heads origin` and `gh
pr view <pr_url>` (for an open PR cortlandd keeps that current by itself:
"While a PR is open" above). Producing it never fetches, pushes, creates or edits a
PR, or writes a queue file. Worker states (`state`) are unchanged by it.

It has: the accepted revision (the newest accepted item's commit, which is
what a PR publishes), the published head (Cortland's record), the PR's
identity and GitHub's answer (state, head branch, base, the head's commit,
its checks, and whether GitHub can merge it),
where Open PR aims (`base.onto`, or what it waits for), the target (the
default branch: this repository's copy, and origin's head when known),
origin's PR head branch, how fresh the evidence is, every phase and fix
with where its accepted commit is (`merged`, `other_branch`: in a PR merged
into another branch than the default one, `on_pr`, `published` by record, `no`, `unknown`, or `not_accepted`), the outstanding ones, and a
`status`, `reason` and `next_action`:

| status | when | next action |
|---|---|---|
| `in_progress` | a phase isn't accepted, or a fix isn't (a draft fix too) | `wait` |
| `waiting` | no PR yet, and its base has no PR (an unpublished parent); or its PR was merged into another branch (a parent's), which the default branch doesn't have yet | `wait` |
| `not_published` | accepted, no PR recorded | `open_pr` |
| `published` | origin's PR head is exactly the accepted commit | `none` |
| `outstanding` | an open PR lacks later accepts (Push to PR), or a merged PR did (a new PR) | `push_to_pr`, `open_new_pr` |
| `merged` | every accepted commit is in the default branch, or in what a PR merged into it had | `none` |
| `closed` | the PR was closed unmerged | `resolve` |
| `diverged` | the PR's head, base or identity changed, or origin's branch has commits that weren't accepted | `resolve` |
| `unknown` | evidence is missing, stale, offline or incomplete; or an accepted commit wasn't recorded | `refresh`, `resolve`, `retry` |

Merged is only ever said with proof covering the accepted commit: ancestry
(the default branch, here or on origin, contains it), or a PR merged into
the default branch whose head commit, as GitHub reports it, contains it. A PR
merged into another branch proves nothing about the default one: the view is
`waiting`, and names the branch it was merged into. A squash merge leaves no
ancestry, so without that PR evidence it isn't called merged; a fix
accepted after the PR merged is outstanding (`open_new_pr`), never hidden.
Fix items, fixes of fixes included, are always listed, accepted or not.

**Evidence.** Each answer is kept per repository and reused while fresh
(2 minutes). `evidence.state` is `fresh`, `stale`, `missing` (not asked
yet, as after a restart) or `offline` (git or gh couldn't answer; `error`
says why). A merged PR's answer doesn't go stale. A PR's status needs
fresh answers: otherwise it's `unknown` with `refresh`, and the reason
gives Cortland's record. When an answer is due, the request that noticed
it starts the lookup in the background, on two shared threads, each
bounded (20 seconds, at most 8 PRs a round), never on the event loop; when
it tells something new, a `queue` event follows so the panel refreshes.
`refresh` (`--refresh`) asks first, on the request's own background thread.

### Merge readiness

Accepted says someone took the work as it was, on the base it was made
on. It doesn't say the work merges into its target as that is now, or that
the two pass their checks together. The view's `candidate` says that, apart
from `status`, which it never changes (`queue::candidateView`,
src/queuecandidate.cpp). It's about one pair of commits: the accepted
commit (`head`) and the commit the target branch is at (`target`). The
target branch is the PR's base, else where Open PR aims.

| state | when | offers |
|---|---|---|
| `ready` | every check passed on exactly these two combined, origin was asked in the last 2 minutes, and the PR, if there is one, is at the accepted commit. Only here is `ready` true | |
| `passed` | they passed, but origin's answer isn't fresh, or the PR doesn't have the accepted commit yet | Refresh, for the first |
| `unchecked` | no conflict, and no finished check of these two | Check with main |
| `waiting`, `checking` | the check waits for its heavy-check permit (and says why), or runs: `Checking with main · build (1 of 3)`, the command from verify.toml that runs, with how long it has run and how long it may take (below) | Stop checking |
| `failed` | no conflict, and a check didn't pass (each is named) | Check again |
| `conflict` | they don't merge: each file, why, and the latest commits on each side that changed it. The card says `Conflict with main · 2 files`; the files are in the drawer and the tooltip | Fix with an agent |
| `unknown` | the target's commit isn't in this repository yet (`git fetch origin`), the accepted branch has moved past what was accepted, or git couldn't try the merge | Refresh |

It's there for work that's accepted and still to be merged: not while a
phase or fix is open, and not for a merged, closed or diverged PR.

**While it waits or runs**, the card and the drawer say so. Once the
permit is granted, `started` says when the checks began, and as each command
starts cortlandd says which (`step`, its 1-based `step_index`, of `steps`),
with a `queue` event: the headline names it. The panel counts the time since
`started` up by itself each second ("2m 40s so far"), without asking
cortlandd. From the moment the check is asked for, `expected` says how long
it may take: "The last check took about 6 min." from the times of this
unit's last saved result (`last_ms`, for any commits), else that it builds
and tests from scratch and can take several minutes.

**What the running step prints.** The drawer shows the running command's
last line of output under that ("[84/145] compiling…"), as `line`. cortlandd
sends a new one at most once a second, however fast the command prints: as a
`queue_merge_line` event of its own, which the drawer shows without
refreshing the queue. **Show output** opens what the step has printed so far,
read only and selectable, and follows it as new lines come; cortlandd keeps
the last 200 KB of each step (`queue_merge_output`), from the start of a line
where it can, and says when the start was cut. It's all shown as plain text,
escapes and \r-redrawn progress tidied as a check's output is: markup in it
is never read. Secrets in the checks' environment are redacted, as in a
check's saved output. The card says neither.

`cortland-ctl queue check-merge <id> --wait` prints `Step 1 of 3: build` as
each step starts (it asks a few times a second, so a step shorter than that
may go unsaid), then the result. It doesn't stream the output: the drawer has it.

**On the card** it shows only when there's something to act on: a check
waiting or running, a conflict,
a check that failed or couldn't finish, an answer that isn't known, or a
target that has moved since the work was made. While the work has all of its
target (the target is still at a commit one of its items was branched from,
`base_commit`, and the branch isn't behind the default branch if that's the
target) and merges cleanly, the card leaves it out; the drawer always has it,
with Check with main (read only under Past runs too: checking changes no item
or branch). When Cortland can't tell whether the target moved, the
card shows it.

**The merge** is tried for every view, with `git merge-tree --write-tree`
(git 2.38 or later; an older one gives `unknown`), which touches no ref,
index or worktree. The answer is kept in memory per pair of commits.

**The checks** run when you ask: **Check with main** in the drawer (or on
the card, when it shows there), or `cortland-ctl queue check-merge <stack|id> [--wait]`. Not from
an agent's pane. Origin and the PR are asked first. cortlandd makes the
merge commit with no ref naming it, checks it out detached in
`.cortland/queue/candidate-runs/`, and runs every check there under the
heavy-check permit (below). It follows the same rules as a worker's checks:

- A `verify.toml` that came from a remote runs only once you've allowed it.
- If any item in the unit, or one it was built on, ran in a sandbox, the
  checks do too, with this checkout as the workspace. The repository's git
  data is read-only to them, so they can't move a ref. An item's
  `sandbox_allow` folders aren't passed on.
- They count as passed only if they ran on exactly the combined commit and
  left its checkout as it was.

No branch, worktree or PR of yours is changed, and these checks fetch,
push and merge nothing. The checkout goes when the checks end, when you stop
them (`--cancel`), and at the next start after cortlandd stopped
mid-check. The commit is left for git's own garbage collection.

**When either side moves**, the result no longer counts: the view goes back
to `unchecked` (or `conflict`), and `outdated` says what moved and what the
earlier check found. A check still running for the old pair is stopped once
a view sees the move, and its result is dropped. A fix accepted later is a
new accepted commit, so it needs its own check. The last result per unit is
kept in `~/.local/state/cortland/queue-candidates/`, outside the repository,
so a clone can't bring one along.

To settle a conflict, use Fix with an agent, then check again once you've
accepted what it commits. With no origin there's no PR, so no such button:
add a fix item that merges the target into the accepted branch instead.

### The next step

The card, the item drawer and `cortland-ctl queue integration` all say the
same thing about a stack's (or loose item's) accepted work, from its
integration view (`queue::nextStep`, src/queuenext.cpp): which PR it is
and where it goes, a headline ("PR #7 is missing 1 accepted item"), why
(the view's `reason`), **what remains** (each phase or fix not on the PR
or merged, accepted or not, with where it is), and **one** next step:

| next action | the card and drawer offer | when |
|---|---|---|
| `open_pr` | **Open PR** | accepted, no PR yet |
| `push_to_pr` | **Push to PR** | the recorded PR is open and lacks later accepts |
| `open_pr` or `push_to_pr`, with status `fix_commits` | **Open PR** or **Update PR**, which accepts them too | a fix you started has new commits ("Fix with an agent" above) |
| `push_to_pr` with `external_push` | **Preview update**, then **Push to PR** / Cancel | someone else pushed to the PR's branch (it's in the accepted commit) |
| any of `open_pr` and `push_to_pr` above, with the merge in conflict | **Fix with an agent** | the accepted work conflicts with the branch its PR goes onto ("Before a PR is pushed" above) |
| `refresh` | **Refresh** | what origin or GitHub has isn't known now (missing, stale, offline) |
| `none` | **View PR** (with a PR) | the PR has everything, or it's merged |
| `none`, the open PR in conflict | **Fix with an agent** | the PR has everything, and conflicts with its target |
| `none`, a check failed on GitHub | **Fix with an agent**, then **Re-run CI** | the PR has everything, and a check failed on it ("While a PR is open" above) |
| `none`, GitHub stopped checks and none failed | **Re-run CI** | the PR has everything, and checks on it were cancelled or never started ("A check GitHub stopped" above) |
| `none`, the open PR behind its base | the button above, then **Update branch** (after View PR too) | the PR has everything, and GitHub says it's behind ("Update branch" above) |
| any that offers Fix with an agent, with `fix_pane` | **Go to agent** | that fix's agent is open; once it has commits ready, Open PR or Update PR takes its place |
| any, with `publishing` | **Opening PR…** / **Updating PR…**, disabled | cortlandd is publishing it now |
| `wait` | nothing: the reason says what it waits for | a phase or fix (a draft fix too) isn't accepted, its base has no PR yet, or its PR was merged into another branch |
| `resolve`, `open_new_pr`, `retry` | nothing: why no update is offered | closed or merged PR, a changed head, base or identity, history this repository can't see, an accept without a recorded commit |

Nothing else pushes: an update is offered only for `open_pr` and
`push_to_pr`, and only with `gh` (otherwise the button is disabled and
says why). The card's base is never changed under you: an Open PR or
Push to PR from the card or drawer passes what it showed, the accepted
commit (`expect_commit`) and where the PR goes (`expect_base`), and
cortlandd refuses with nothing pushed if either changed since ("the PR
would go onto X now, not Y as shown. Refresh and check where it goes"). A
PR whose base changed on GitHub is `diverged` (`resolve`), never
retargeted. Preview update runs `queue_stack_pr` with `preview` and shows
what it found (origin's head, pushed from elsewhere); **Push to PR** then
pushes only if origin still has that (`expect_remote`).

After every Open PR, Push to PR or preview that fails, and every one that
pushed, origin and GitHub are asked again: cortlandd looks them up in the
background once the request ends (success or failure), and the panel
refreshes with `refresh`, so the card says what happened ("PR #7 has
everything accepted") rather than what it thought before. Clicking Push to
PR again once the PR has the commit pushes nothing and creates nothing.

**One at a time.** cortlandd publishes a unit once at a time: a second
`queue_stack_pr` for it (a double click, the card and the drawer, another
window, a retry after the panel stopped waiting) is refused with `code:
"publishing"` and nothing is sent. Meanwhile its integration view has
`publishing: true`, and the next step is `publishing`: a disabled
**Opening PR…** or **Updating PR…**, in every window. Units on different branches
run independently. If it fails once the window that asked is gone, the view keeps
why (`publish_error`, shown as "The last try failed: …") until the next try
or accept. A `gh pr create` stopped for taking too long isn't taken for a
failure before GitHub was asked whether the PR is there.

**What the panel shows meanwhile.** A click shows at once: Open PR, Push to
PR, Preview update and Refresh on that unit's card and drawer alike, Mark
ready and Move to draft (an item's, a track's) as **Marking…** and
**Moving…**. The item's state stays what cortlandd last said; the button is
pending until the panel shows an answer asked for after cortlandd
confirmed. A failure stays beside the button. No answer to Open PR within
a minute is neither success nor failure: the panel asks cortlandd, origin
and GitHub (**Checking…**) and offers what they say; if they can't be
asked, only **Check again**, never another push. The panel never sends a
push again by itself.

`cortland-ctl queue integration [stack|id] [--refresh]` prints each view
in words, for a terminal:

```
Parser (stack snm4z): PR #7 is missing 1 accepted item
  Status:    outstanding
  PR:        #7 https://github.com/o/r/pull/7 (head queue/qa-parser, onto main, open)
  Accepted:  queue/qf-fix at 3f2c1d9 (qf)
  Published: 9ab01e2 at 2026-12-13T20:11:02Z
  Origin:    queue/qa-parser is at 9ab01e2
  Remains:   qf · Cover the empty case (fix): not on the PR
  Why:       PR #7 has 9ab01e2; qf accepted since isn't on it: Push to PR moves it to 3f2c1d9
  Next:      Push to PR, from its card in the Queue panel (cortland-ctl doesn't publish)
  Evidence:  fresh, checked 4 s ago
```

With a `candidate` (see "Merge readiness"), a **Merge** section after Why
says whether it merges, with a line per file in conflict or check that
failed. The card and drawer show the same under the next step, with its own
button.

`--json` prints the views instead, each with its `next` (nextStep's
object: `action`, `label`, `enabled`, `headline`, `tone`, `remains`, `pr`,
`onto`, `note?`, `expect_commit?`, `expect_base?`, `merge?`). `queue list` and `queue
show` print what they always did. cortland-ctl doesn't publish: Open PR and
Push to PR stay the card's (and the drawer's) buttons, which you click.

The card comes with one desktop notification, "Queue: stack <title> is
ready for a PR" (with `[notifications] needs_input` on). Loose items (no
stack) have no such card: their own review is the whole review.

Every queue change, and each of these needs-you notices, also goes out on
the public events stream (`cortland-ctl events --type queue`, and
cortland-api's `GET /v1/events?type=queue`) as `{type: "queue", root, repo,
needs?, at}`, so a phone or a script can refresh or notify without a
window (protocol.md §4.3).

### Landed work

The integration view is about one unit and its PR. The last question is
about all of it: did everything you accepted reach origin's default branch?
A PR that GitHub calls merged may have gone into a parent's branch after the
parent had landed, and a fix may have been accepted after its PR merged.

To find out, run

```sh
cortland-ctl queue audit [stack|id] [--json]
```

It checks the whole queue, or one stack or loose item, and is only in the CLI:
the panel doesn't show it. It reads only: origin is asked (`git ls-remote`) at
the start and again at the end, GitHub about the recorded PRs, and the rest is
this repository's history. It fetches, pushes and merges nothing. Agents'
panes may run it.

**What it goes through** is the item and stack files, not the cards and
tracks: every accepted phase, loose item and fix at any depth, those whose
card you dismissed, under Past runs or under a dropped fix included. Each is
looked for by its `accepted_commit` in the default branch, as origin names
it, at the one commit the answer names:

| status | when |
|---|---|
| `landed` | the commit is in the branch's history, however it got there (a commit put there directly counts); or a recorded PR had it and was merged as a commit that is |
| `absent` | it isn't, and its PR says where it is: open, closed, merged into another branch, or merged before this was accepted |
| `no_record` | it isn't, and no PR is recorded: never published, or squashed by hand, which can't be told apart |
| `unverifiable` | the evidence doesn't tie up: no accepted commit on record, a PR whose head or identity isn't the recorded one, a head rewritten before it merged, a merge the branch no longer has, or the same changes there under other commits (rebased or cherry-picked by hand) |
| `unknown` | it can't be looked for now: offline, GitHub didn't answer, a commit this repository doesn't have, a shallow clone |

A squash leaves no ancestry, so it counts only by its PR: the recorded URL
and head branch, a head that has the accepted commit, and a merge commit in
the default branch. A squash into a parent's branch is followed the same way
to where that branch went.

**PR coverage is listed apart**: which of the accepted work each PR brought,
one PR often several items', whatever became of it. An item with no PR
recorded is listed too, landed or not.

**All clear** takes all of this, and otherwise the answer says what's missing:
every accepted commit landed, nothing unresolved (a draft, or work not
accepted yet: "landed, with items unresolved"), every record there (a stack
file or item that's gone or unreadable is named), and origin and the queue the
same at the end as at the start. `cortland-ctl` exits 0 only then. An
answer is about that moment: run it again once the queue or origin changes.
Dropped items are listed as left out.

**What's next** is for you to do: merge this PR, open one from that branch,
fetch and verify again. Commands given with it only read or fetch.

It is about integration history: a commit that landed and was reverted later
still landed. Runs that retention removed have no files left to check.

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
   - The bug doesn't block it: it compares it with the original task's goal.
     An edge case that was there before, or a cleanup beside the goal, only
     gets a note in its report, for you to queue separately if you want it.
     Otherwise it runs `cortland-ctl queue add --fix-of <id>` and carries on. That creates a draft fix item at the end of the item's
     stack, after its last item that isn't dropped. With no stack it goes
     after the newest fix of that item that isn't dropped (a fix of a fix
     counts), or after the item itself when it's the first, so it builds on
     the newest branch.
     It's compared with what's known first (Before a fix item is added,
     below).
3. **You find it after phase 1 was accepted and phase 2 is built on it.**
   Don't slide a fix underneath phase 2, because that means rebasing a branch
   an agent is working on. Add a fix item (Panel: "Add fix" on phase 1, or
   `queue add --fix-of q7k2m`). It goes at the end of the stack, built on the
   newest branch. Phase 1 shows "follow-up fix: q8wn3", and merging the stack
   in order takes the fix with it.

**Marking a fix ready moves it up.** A fix is added as a draft at the end
of its stack. When you mark it ready, it moves in front of the first item
after the phase it fixes that hasn't started yet, so it runs next. It takes
that item's place in the chain, and the item then runs after the fix, on
top of it. With phases 1 to 4 and a fix for phase 1: if nothing after
phase 1 has started, it goes before phase 2. If phase 3 found it and 1 to 3
have started, it goes before phase 4, built on phase 3's branch. If
everything has started, it stays at the end. Fixes already moved up keep
their place, so a second fix for phase 1 runs after the first. A fix never
moves ahead of one that's done or started, even with an unstarted item before
that one: it starts from the newest accepted fix, not from the phase as it
was before it. A loose item's fix marked ready goes after the newest of the
item's other fixes that's ready, started or done; a draft it passes over goes
after it when marked ready in turn. Dropped fixes are skipped. If the fix a
ready one waits on is dropped later, move it to draft and mark it ready again.
On the
track a fix still hangs off what it fixes; its tooltip says what it runs
before, and the panel says where it went when it moves. A draft fix says
when it runs on a line of its own, as its place under its parent doesn't:
"Waits for the phase 4 fix q… (running)", from `after`, or "Once marked
ready, runs before phase 4" when Mark ready would move it up.

### Before a fix item is added

A long-lived stack keeps finding what's known: a failure main fixed after the
stack started, or one that another fix already has. (Stack sdbqm found #71's
and #75's failures again, and one draft had a test qr5m5 had, plus one nobody
did.) So `queue add --fix-of` compares the finding first
(`queue::checkFollowUp`, src/queuefollowup.cpp), in one bounded look:

- **By failing tests,** never titles, which every fix of a phase inherits.
  They're the ones given with `--test` (kept as `tests:` in the item), else
  those the spec names (`DaemonTests::x`, `test_x`, or a camelCase name in a
  sentence about tests). `A::x` and `B::x` are two tests. With `--test`,
  another item's test that the spec only mentions isn't what it's for.
- **With every item in the queue:** loose, in any stack, fixes of fixes,
  accepted and dropped ones too. A finding that names no test is compared by
  its whole text, and with open items by the names of code in both (two or
  more). The item it's a fix of, once started or on the branch, and its
  finder's own don't count.
- **With the default branch:** what it has that the finder's branch doesn't.
  That's the item's branch for a worker or reviewer, else the newest of the
  stack. An accepted item's commit may be on this branch, on main only, or
  on neither (on either, a squash merge counts, as in Waiting for the
  merge). Commits
  that name a test, or change lines that do, or change a source file the spec
  names (not a test file: those change all the time) count too.

**What it says, and what to do:**

| Found | It means | What to do |
|---|---|---|
| An open item has the test | in the queue already | add nothing, name it in the report |
| Accepted, on main, not on this branch | fixed upstream, not on the stack | report that the stack needs main brought in, and the test run again |
| Accepted, on this branch | its fix is here | run it again on the latest commit; still failing is worth adding |
| Accepted, on neither | waits for its merge | report it as waiting on that |
| Dropped | you decided against it | say what has changed |
| A commit on main names the test or changes the file | may be fixed there | read it, test on main if possible |

**An agent's is held, never dropped.** When anything is found, an agent's
command adds nothing and fails with the list: each item with its spec, where
it is, and what to do. The agent then adds nothing and says so in its report;
or adds only the part nothing has (the message names those tests); or runs it
again with a reason, `--distinct "<why>"` (another problem, or it fails with
that fix in) or `--uncertain "<why>"` (it can't tell). The reason must name
every item found, so one added since the agent looked holds it again. With
its reason it's added as a draft like any other, and the spec ends with
**Checked before it was added**: the reason, what it was compared with, the
tests left to other items, and the main commit it was compared with. You see
that in the drawer, and its worker reads it. What you add yourself is never
held; `queue add` only says what was found (`checked`).

**Two reports at once:** the comparison with the queue and the adding are one
step in cortlandd, so the second of two reports of one failure sees the first.

**Bounds, and what it can't see.** At most 8 tests and 8 files are looked up
in git, 5 commits for each, 15 seconds in all, plus 8 seconds to ask origin
whether main has moved. It never fetches. When origin's main is past the copy
here, or can't be asked, or a search didn't finish, the reply and the draft
say what wasn't checked; that alone never holds a finding. A test named by
neither spec isn't seen as shared.

Nothing here merges, rebases, drops an item, marks one ready or changes what
an agent may do: its items are still drafts with the same fields left out.
`--check` compares and prints JSON without adding.

## States

```
draft ──ready──▶ ready ──(slot free, deps met)──▶ running
ready (never started, not being started) ──move to draft──▶ draft
running ──worker reports, uncommitted changes left──▶ running (file list sent back, max 2 rounds)
running ──worker reports──▶ checking ──pass──▶ review (agent review, then you) ──accept──▶ done
                                    └─fail──▶ running (failure sent back, max 1 automatic round)
                                              └─fails again──▶ review (marked failing)
review ──send back (your feedback)──▶ running
review | blocked | stale ──retry──▶ ready (fresh worktree, spec possibly edited)
running ──worker asks / stuck at a prompt──▶ blocked ──you answer──▶ running
running ──idle without reporting, nudged, idle again──▶ blocked ──it works again / you message it──▶ running
running ──worker exits / times out / its pane or session is gone──▶ review (with reason)
running | checking | blocked | review ──dependency retried or dropped──▶ stale
any ──drop──▶ dropped
```

- **Review gate:** passing checks only gets an item to `review`. Only you
  move it to `done`, unless you let the reviewer accept (`review: accept`,
  see The reviewer). Done means accepted, and it doesn't merge. Merging
  stays an ordinary git step (the Changes panel already has one for a
  worktree).
- **No checks configured:** an item can't be marked ready unless its
  `done_when` is a sentence. In that case review shows the worker's report
  and no check result, and the panel notes that this repo has no checks.
- **Uncommitted changes:** the checks run in the worker's worktree,
  uncommitted files included, so a file the worker forgot to `git add`
  would pass them and the review, and be missing from the branch. So a
  report first runs `git status --porcelain=v1 -z --untracked-files=all` in
  the worktree (files git ignores don't count). Anything left: the checks
  don't run, the item stays `running`, and the worker gets "You left
  uncommitted changes: <files>. Commit them, or delete them if they're
  scratch, then report again with cortland-ctl report." (logged to the task
  as `uncommitted`). At most 2 such rounds a run (`commit_rounds`, reset by
  retry); after that the checks run anyway, and the leftover files are kept
  on the item (`uncommitted`): the drawer says so ("Uncommitted, so not on the branch: …") and the
  reviewer's brief names them. A report whose worktree is gone or isn't a
  git checkout goes on to the checks as before, with "couldn't check for
  uncommitted changes: <git's error>" on the item (`commit_note`), which the
  drawer and the reviewer's brief show too. Where a sandboxed agent works, the
  look runs no git filter but Git LFS's, git-crypt's and `cat`, so git can
  list a file that uses another one as modified when it isn't. One whose size
  or mode isn't what git recorded has changed, and counts. For any other,
  Cortland can't tell: it isn't sent back, and `commit_note` says "can't tell
  whether these have uncommitted changes, as git's filters are off where a
  sandboxed agent works: <files>".
- **Move to draft:** a hold on one item, yours alone (`queue_unready`,
  `cortland-ctl queue unready <id>`, or **Move to draft** beside the item in
  its track, on a loose item, a waiting phase or a fix, and in its drawer).
  It isn't Drop, a cancellation or Pause runner: the item goes back to
  `draft` and waits; the runner stays on and every other eligible item
  starts as before. Only a `ready` item that has never started: no task,
  worker, branch, worktree, start or report of this run (a retried item's
  were cleared by its retry, so it counts), and nothing of it live in
  `cortlandd` (the runner starting it, its checks, a review, an open task).
  `cortlandd` decides against the item file and the runner as they are when
  the request arrives, on the same event loop as the runner's start, so a
  stale panel can't win a race: if the runner already claimed it (its
  worktree and worker are being set up), the hold is refused with why
  ("The runner is starting q… already …") and nothing is touched; if the
  hold is saved first, the runner's start, which reads the file again
  before it claims an item, passes it over. It never stops a worker or
  removes a worktree. Only the state changes (and a "couldn't start" reason
  is cleared): spec, order, stack, `after`, fix links, worker, review and
  sandbox settings stay, and it's a file like any draft, so it outlasts a
  restart. Items after it wait for it as for any draft, and a draft fix
  still holds its stack's Stack ready and PR actions (Stack ready). **Mark
  ready** lifts the hold, through every check Mark ready makes, the trust
  of privileged fields included (`queue ready` records your approval
  again). Not from an agent's pane. `queue unready` is not `queue draft`,
  which drafts an answer to a worker's question (Ask an agent).
- **Send back count:** there's no limit when you're the one sending. The
  reviewer's own send backs stop at `max_review_rounds`, the lead's after them
  at as many again, and the automatic
  round on failed checks is limited to one.

## The runner

Lives in `cortlandd`, beside its tasks (`tools/daemon/daemonqueue.cpp`). Queue
tasks are ordinary daemon tasks, so the runner was moved there from the
window early (it was planned for phase 5): a second copy of the task system
in the window would drift. It still needs a window to show workers in (see
below), and the overnight window, prompt policy and summary stay in phase 5.

- One runner per repository, started by `cortland-ctl queue start` or the
  panel. It's off by default. Stopping starts nothing new; workers already at
  work carry on.
- **Across restarts:** on or off, and why a usage limit paused it, are kept in
  `.cortland/queue/runner.json`. A runner that was on goes on when `cortlandd`
  starts again (an upgrade, a rebuild, a crash), by itself, once a window is
  open to show its workers; one that was paused stays paused, with its reason.
  The file alone starts nothing, as it may have come with a clone: the
  repository must also be one you started on this `cortlandd` (its socket),
  which Cortland keeps in `$XDG_STATE_HOME/cortland/queue-runners.json`. So a
  second `cortlandd`, such as a development build, never takes over a queue
  until you start it there.
- **Concurrency:** `[queue] max_running = 2` (per repo), counting running,
  checking and blocked items. Capped by the 16-pane tab limit. A checking
  item whose checks wait for their turn (below) doesn't count.
- **Heavy checks:** a report's checks, and `cortland-ctl verify`, build and
  test the whole repository; its worktrees share one machine and its build
  lock. So `cortlandd` runs `[queue] heavy_checks = 1` of them at once per
  repository, every linked worktree together, whatever `max_running` says;
  the rest wait in the order they asked (the item's row says what it waits
  for and where it stands in line), and other repositories go on. A
  worktree has one run at a time: a report's checks don't take a run that
  started before the report, they run after it. A wait past
  `[queue] check_wait = "1h"` gives up and the item is yours ("checks
  couldn't run"), not the worker's to fix. `cortlandd` runs them, so they need
  no window: closing it before the report or while they run changes nothing.
  `[verify] auto_send` (off by default) decides whether a failure also goes to
  a worker in a tab after its turn, as for any pane; the queue's own round is
  separate.
  Only a worker whose program has ended needs one: with none open its checks
  wait, however long ("Waiting for a window to run its checks in", no slot held), and
  start by themselves once one attaches; that window closing while they run
  ends them ("checks couldn't run"), yours to recheck. Dropping, retrying or a stale
  item leaves the line; checks already running finish and their result is
  dropped. Items left checking when `cortlandd` stopped have their checks
  run again when it starts, in the order they reported. An upgrade does the
  same: a newer `cortlandd` taking over stops the checks (and a comparison
  with the base), the item stays checking, and they run again there, with no
  automatic round spent. The wait is kept on
  the item (`checks_wait_ms`); `queue status` has the line, each wait and
  the peak (`heavy_checks`).
- **Narrowed checks:** a `narrow` entry in the repository's `verify.toml`
  (`{ paths, check, name? }`; README, Checks) runs one check instead of
  `commands` when an item changed nothing outside `paths`. It takes no
  heavy-check permit and waits for none, so `checks_wait_ms` is 0. It's for a
  report's checks and the worker's own `cortland-ctl verify`. Checks you ask
  for (Recheck, Update and recheck, Run checks) and `verify --full` run every
  command, and so do checks after a turn.
  - What counts as changed: all that differs from the item's `base_commit`,
    in its commits, its index and its files, untracked ones too. A rename
    counts as both its paths. Only `.gitignore` files hide anything.
  - Every command runs instead when: a path is outside the entry's `paths`;
    `check` was changed, or isn't an executable file of the base commit;
    `.cortland/verify.toml` was changed, or is the worktree's own and not
    the base's; the branch isn't made from `base_commit`, or there's none;
    nothing changed; the change has a link or a nested repository; the index
    has assume-unchanged or skip-worktree entries; git fails; a sandboxed
    agent there can write the git config; other checks wait or run in that
    worktree; or the window is from before this. The task's log says which.
  - It's decided before the check starts and again in the process that runs
    it. It's looked at once more when the check ends: a change no longer
    covered makes the result stale, never a pass.
  - Trust, the sandbox, the timeout and kept evidence are as for any check
    (a fetched `verify.toml` lists its narrow checks in the dialog). The
    attempt's `evidence.narrow` says what it was for. A failure is compared
    with the same check on the base, then goes back to the worker as usual.
- **Every check attempt is kept:** each time an item's checks end (passed,
  failed, couldn't run, stale) a line is added to
  `.cortland/queue/reports/<id>.attempts.jsonl`, beside its report and
  outside the evidence folder its worker may write. It has what the result
  was for: the commit and working tree checked (`evidence`), the item's
  `base_commit` (the commit its base had when its branch was made, pinned
  then), fingerprints of the commands and of the environment (a hash; no
  value is kept), and each check's command, exit kind, failing tests,
  replay and output (bounded, secrets masked). Nothing rewrites an attempt;
  a retry, a restart or a refresh only adds (the oldest after the first go
  past 200). `queue show` lists them as `check_attempts`.
- **Checks that had nothing to run:** a check that skips everything because
  nothing changed (`bin/test --changed-only` here) can say so with one line,
  the last it prints:

      cortland-check: unchanged since last pass

  It still passes, as ever: only its exit code decides that. How this was
  verified then says "5 checks passed, 4 unchanged since last pass" once it's
  opened, and each such check says "unchanged" in the output list. The line
  counts only word for word, on a line of its own with nothing but blank
  lines after it, in a check that passed; so a check that goes on to run
  something isn't taken for one that didn't. No other check is affected.
- **Suspected intermittent failures are yours:** when a check whose
  `verify.toml` entry sets `tests` and `replay` fails with one test, that
  test runs once more alone (README, Checks). If it passes there, the check
  still failed: the item comes to you ("checks failed, suspected
  intermittent"), with no automatic round to the worker and no agent review
  or accept. Mixed with real failures, only the real ones go to the worker.
- **The base: only new failures go back to the worker.** When checks fail
  in a way the worker could fix (failed or ran too long, not a suspected
  intermittent failure), the item stays checking while they run again on
  its pinned `base_commit`, never on where its base branch is now: in a
  disposable detached worktree of that commit
  (`.cortland/queue/baseline-runs/`), as its own checks ran (the same
  window or cortlandd, the worker's sandbox with that worktree bound in,
  the same environment, commands, timeout and lock budget, only those
  allowed to run: a verify.toml that's untrusted or declined runs nothing),
  through the last check that failed, waiting for the heavy-check permit
  like any check. Each failing test (or check, when its tests can't be
  read) is then a **regression** (it passes on the base), a **baseline**
  failure (it fails there too), **intermittent** (it passed alone),
  **environment** (it never finished: a lock wait that gave up, a stop) or
  **unknown**, mixed results each on their own. Only regressions go to the
  worker, in the automatic round, with only their output; the rest are kept
  in `checks_detail` and the attempt's `baseline` for the review and you.
  With no regression the item comes to you ("checks failed, nothing shown
  new against the base …"). It's unknown, and yours, when there's no
  pinned base, the checks ran with uncommitted changes (dirty inputs), the
  worker's pane is gone, the base can't be set up, its checks can't run
  there (trust refused) or don't stand for it: another commit, a checkout
  that wasn't clean or changed while they ran, other commands or another
  environment than the item's. A base result that stands for it is kept
  (`reports/baselines/`, by the commit, the commands' and environment's
  fingerprints and the sandbox) and reused only for identical inputs. The
  worktree is removed when the comparison ends, the item stops checking
  (retried, dropped, stale, a new report: its run is stopped too), and
  when cortlandd starts (whatever an earlier one left). The base's run is
  never a check of its own: nothing in it triggers checks, a comparison or
  a send.
- **Why checks failed, and what's next:** one explanation per item
  (`checks_explain`, src/queueexplain.h), worked out by cortlandd from the
  item, its last kept attempt and what git says now, and said the same way
  by the panel (the drawer, the review box, the Needs you card)
  and `cortland-ctl queue why <id>`, so they always agree. It has a
  headline and why; the time waited for the heavy-check permit apart from
  the time waited for a lock (`build/.lock`) and the time the checks ran;
  each failing test with its class (new, fails on the base too, suspected
  intermittent, couldn't finish, unknown) and why; the attempt it's from
  (n of all kept, what ran it: a report, a recheck or an update, the
  commit and the pinned base), with every earlier attempt a tap away
  (Earlier attempts) and in `queue show`; and the one next step:
  - *wait*: the checks wait their turn or a window, or run;
  - *worker*: new failures went back to the worker (its automatic round);
  - *Recheck*: run every check again, as the worktree is: offered for a
    lock that gave up, a suspected intermittent failure, a stale result,
    checks that couldn't run, or a pass of an earlier commit. It's the
    filled button on the Needs you card then, and Accept isn't: the work
    isn't checked. Only when
    it's safe: the item in review, no agent reviewing it, its worker's pane
    open (the checks run there), its worktree there and clean (a result of
    uncommitted changes wouldn't stand for its commit). Its result is
    yours: no automatic round, and a regression it finds stays with you;
  - *Update onto <base branch> and recheck*: when something fails on the
    pinned base too (or couldn't be told apart) and the base branch has
    moved on from the pinned base, it may hold the fix. You press it; it's
    never done by itself. It rebases the branch's commits since the pinned
    base onto the base branch's commit you were shown (`expect_onto`), from
    the branch's commit you were shown (`expect_head`); if either moved, it
    stops with nothing changed ("look again"). It refuses uncommitted or
    untracked files in the worktree (Cortland never stashes or discards
    them), an item with a PR, one whose branch another item already started
    on, and a base branch that no longer holds the pinned base. A conflict
    is aborted, the branch put back where it was, and the error names the
    files: resolve it by hand, or send it back for the worker to update.
    When `cortlandd` runs `git worktree add` or `git rebase` on a queue
    branch, hooks from `.git/hooks` or an absolute `core.hooksPath` outside
    the checkout and its worktrees still run, while a relative or
    in-checkout `core.hooksPath` (such as `.githooks`, which a sandboxed
    worker can commit into) is disabled. A hook in an allowed folder that's a
    link into the checkout or its worktrees (`.git/hooks/pre-rebase` →
    `../../scripts/pre-rebase`) is the worker's to write too: with one there,
    no hook in that folder runs. `.git/hooks` is off too when a sandbox could
    have made the repository: its git directory is in a sandbox's workspace
    and isn't the `.git` that workspace had when the sandbox started. And `.worktreeinclude` never writes
    through a symbolic link committed on the branch. The same goes for the
    worktrees of a comparison with the base and of a merge check, and for
    the fast-forward before a fix. For all of these:
    - A hook defined in git config (`hook.<name>.command`) runs only when
      its command is one absolute path outside the checkout and its
      worktrees, with no arguments; any other is turned off.
    - Git filters (`filter=<name>` in `.gitattributes`) run only when they're
      Git LFS's, git-crypt's or `cat`, and the program isn't one from the
      checkout or its worktrees. Any other is turned off, and if a file the
      command could write uses it (for a rebase or fast-forward, any file in
      the worktree or in a commit it replays), Cortland refuses before
      anything changes: `<files> use the git filter "<name>", which Cortland
      doesn't run on a branch an agent can write. Run it in a terminal.` A
      filter no file uses is no obstacle.
    - Cortland also refuses when git would read config from a file an agent
      can write: one in the main checkout, its worktrees folder or the
      worktree itself, there yet or not, such as an `include.path` of
      `../.gitconfig`. The repository's own `.git/config` is fine, as
      sandboxes can't write it. `includeIf` counts as it will be in the new
      worktree, on its branch.
    - If git can't answer one of these questions, that's a refusal too.
    Only then is `base_commit` moved to the new commit (logged in the task
    file and in `reports/<id>.base-updates.jsonl`, `queue show`'s
    `base_updates`, conflicts too), and every check runs again;
  - *review*: yours to decide (send back, accept knowing it fails, retry).
  Nothing clears a failure but a pass of every check on the branch's
  commit as it is now: a replay that passed alone, a recheck still running,
  or a pass of an earlier commit leaves it failing (`cleared: false`).
- **Stale results are rejected:** when the working tree or its commit
  changed while the checks ran, their result is for neither: it isn't
  published as a pass or a failure, nothing goes to the worker, and the
  item comes to you ("checks' result is stale").
- **Where workers live:** one tab per queue, one pane per item, and nothing
  else: each stack has its own tab, `Queue · <stack title>`, and each item in
  no stack its own, `Queue · <item title>` (its fixes join it there). Two
  queues never share a tab, so a tab's badge is about one queue. The first
  worker's pane opens the tab, in the background; later workers of the same
  queue split beside a worker there. You can click in and
  watch any time. A worker's pane stays open through review so Send back
  reaches the same session. It closes on accept, drop or retry, and the tab
  closes with its last worker. If you close the tab, the next worker opens a
  new one. With no window attached, nothing starts and `queue status` says
  why (headless workers can come later).
- **With no window open,** what needs a pane waits for a window and goes on by
  itself, once, when one opens. The rest doesn't need one:

  | Waits for a window | Doesn't |
  |---|---|
  | starting the next item's worker | a worker already at work, and its report |
  | resuming a worker that's gone | a report's checks, and a failure sent back to its worker |
  | the checks of a worker whose program has ended | a reviewer already at work, its verdict and what follows from it |
  | starting an item's reviewer, or replacing one that's gone | what you decide with `cortland-ctl queue` (accept, decide, drop, retry, or send back to a worker still open) |

  A window that closes while a pane it was asked for is opening (a worker's,
  started or resumed, a new lead's, or an agent's asked to draft an answer)
  fails that start, as when the pane can't open. If the pane opened all the
  same, its agent is stopped before its worktree or files are removed, and one
  that opens later is stopped as it opens.
- **Worker:** the item's `worker:` command, else `[queue] worker` (default
  `claude`), started with `task_spawn` and Cortland's brief. The task's
  request is the spec verbatim plus a handoff note per dependency (its id,
  title, branch, spec file and report); the report is kept in
  `.cortland/queue/reports/<id>.md` because a sandboxed worker can't read the
  main checkout. The worker's role is the item id.
- **Evidence:** each item has an evidence folder,
  `.cortland/queue/reports/<id>/`, made when its run starts. The worker's
  brief says to save screenshots, recordings and other evidence there (not in
  a scratch folder, which is gone by review) and to cite them in its list
  (What they ran) or, by that path, in the report. Its sandbox gets that folder read-write (and no more of the
  main checkout than that and the task folder); the reviewer's gets it
  read-only, and its brief points at it for interface changes. A retry keeps
  what's there: the new run adds to it. `queue show` lists the files
  (`evidence`), the drawer shows them (pictures as thumbnails, other files as
  links; see "How it was verified"). A tap on a picture, or on a claim's link
  to one, shows it large over the whole window (`QueuePictureViewer.qml`),
  with the item's other pictures on ← and → and the buttons at its sides;
  another tap shows it at its own size, and Esc, the X or a tap beside it
  closes it. A tap on another file opens it in the editor. A sandboxed agent
  wrote them, so they never open in the system's apps, where a `.desktop` or
  a script would run outside the sandbox; only a video does (its kind and its
  extension both say so: mp4, webm, mkv, mov, avi), and only once it's
  checked again as you open it: a regular file, not a link, inside the
  evidence folder (itself not a link), whose content (not its name) is a
  video. Pictures are only decoded, by Cortland itself, off the main thread:
  at most the one shown and its two neighbours are in memory, one of more than
  64 million pixels is scaled down to that many, and one that would take over
  1 GB to decode says it can't be shown.
- **What they ran:** a worker's report and a reviewer's verdict can carry a
  short list of what was run or looked at and how it came out, and of what
  wasn't shown: `cortland-ctl report "<text>" --claims <file>` and
  `cortland-ctl queue verdict <id> <verdict> "<text>" --claims <file>`, or
  `--claims -` for stdin, with the same JSON:

      {"claims": [{"what": "bin/test daemon", "result": "674 passed",
                   "file": "daemon.txt"}],
       "not_shown": ["the new message was never seen failing"]}

  - **Limits:** at most 5 claims and 3 gaps (`not_shown`), one line each, up to
    120 characters (a claim's `what` and `result` together). `file` is
    optional: a regular file in the item's evidence folder, by its name there
    or its whole path, held to the checks evidence is opened with (no link,
    nothing outside the folder).
  - **When it's wrong,** the report or the verdict goes in all the same, and
    `cortland-ctl` says what was wrong: an entry that can't be taken is left
    out, a claim with a bad file is kept without it, and past the limit only
    the first ones are kept.
  - **Whose:** only the item's worker, for its report, and its current
    reviewer, for its verdict; each only its own. They're what an agent says:
    How this was verified shows them under Worker reported, Reviewer and Not
    shown, as plain text, never as run by Cortland, and they change neither
    the checks, a verdict nor what may be accepted.
  - **For how long:** the worker's is kept on the item (`report_claims`) until
    it works on (a send back, a resume, a retry, or failed checks that go back
    to it) or reports again; the reviewer's is in its entry in `reviews`, and
    only the current round's shows.
  - The briefs ask for the list, and for no repeat of it in the text.
- **Reviewing from a remote client:** `queue_item_diff` gives an item's own
  changes (its files and the patch, or one file's) and `queue_evidence_read`
  one picture or text file from its evidence folder, both over the control
  socket, so also through `cortland-api`. They open no checkout or window and
  change nothing. `queue_item_diff`'s `commit` is what was read: accept with
  it as `expect_commit`, and nothing newer is accepted unseen. The diff is of
  the commit a push sends, whatever replacement refs, a grafts file or a commit
  graph in the repository say, and in a partial clone it fails rather than fetch what's
  missing (git 2.45 or later). They're yours,
  not an agent's: an agent's pane is refused. Fields and limits:
  docs/protocol.md, section 13.9.
- **Not proof:** the standalone proof flow (`cortland-ctl proof`, the proof
  card, a lead reading `workers[].proof` in `task status`; README, "Proof")
  is for a lead's own workers and plain panes. A queue run's task leaves it
  out entirely: no proof in briefs, `cortland-ctl proof` refused, no card
  row, no `proof` in `task status`, and the card's `task_send_back` refused.
  Evidence goes in the folder above; Accept and Send back are the queue
  panel's.
- **Cortland as lead:** the task's `leadPane` is the sentinel
  `queue:<repo root>` instead of a pane id. Mail "to the lead" goes to the
  runner instead of into a pane:
  - `report` → uncommitted changes in the worktree go back to the worker
    (see States); else `checking`, then `verify_run` on the worker's pane (the same
    checks a window runs for task workers, forwarded to the window as
    today). Pass → `review`; fail → the failure goes back to the worker once
    and the item returns to `running`; failing again → `review` marked
    failing. A repo with no checks goes to `review` with `checks: none`.
  - `question` → `blocked`, with the question as the reason. Your answer goes
    back from the drawer's answer box or `cortland-ctl send <pane> …`, which
    unblocks it. The item leads Needs you, the worker's row in the Agents
    inbox moves to Needs input ("Asks you (queue)"), and a desktop
    notification goes out (with `[notifications] needs_input` on).
  - `exit` → `review` with the exit code as the reason.
  - **No exit at all:** a pane closed in the window (or its tab), `task
    close`, or a cortlandd that stopped ends the worker's session without an
    exit event (the pty goes with its exit signal). A running item whose
    worker's session is gone goes to `review` the same way (a blocked one
    already takes Retry and Drop):
    at once when its session ends ("the worker's pane closed before it
    reported"), and on the queue clock's sweep otherwise: after a restart,
    at the first queue action ("the worker's session is gone: Cortland
    restarted before it reported"), or a worker whose pane never opened
    within a minute of its start. The worktree is left as it is; when it
    holds uncommitted changes the reason says so. Retry and Drop then work
    as for any item in review. A worker that is alive is left alone, and a
    pane closed by accept, retry or drop (its task finished) doesn't count.
  - `agent_state ready` (stuck at an approval prompt) → `blocked`, with
    "waiting on a prompt in pane N", until the agent works again. The drawer
    shows the pane's text and Go to pane instead of an answer box, which
    can't pick a menu option.
  - `agent_state done` with no report (the turn ended): the runner reads the
    pane. A usage limit pauses the runner with the reason in the panel
    header ("you resume") and blocks the item; tell it to go on once the
    limit resets. A sandbox denial blocks the item with "sandbox denied:
    <what>"; Allow for this item (`queue allow <id> <path>`: the path is
    mounted read-write on a fresh run) or re-run it unsandboxed (`queue retry
    <id> --unsandboxed`). Workers are told to ask "sandbox denied: …" too.
    With `[sandbox] allow_hosts`, a worker stopped by a host its sandbox
    refused is blocked with "sandbox denied: <host>" as well, before any of the
    other checks: its agent shows the refusal as a network or API error. The
    runner goes by what the pane's proxy refused during the turn
    (`queue::NetworkTurn`). A refusal the agent carried on after, with two more
    hook reports of work, doesn't count. Of the rest, the host asked for most
    does if no listed host sent anything all turn, or if the screen names it or
    shows a network error. The item stays blocked when the worker then exits
    with an error. The drawer lists the refused hosts with the `allow_hosts`
    line for each: add it to `config.toml`, then Run again (`queue retry`), as a
    running worker keeps its list. There is no per-item setting for hosts, and
    `queue allow` takes paths only. When none of this settles on a host, the
    turn is judged as any other, and the drawer still lists what was refused.
    A worker whose CLI isn't logged in ("Not logged in · Please run /login",
    and Codex's and agy's own words) blocks the item at once with "Not logged
    in in pane N: run /login there, then send it a message" ("log in there" for
    any CLI but Claude; blocked kind `login`, "Blocked · not logged in"), with
    a note in the task log. That goes for a sandboxed worker or not, and comes
    before a denial or an API error; the runner stays on. Go to its pane and
    log in, then send it a message (Send answer with the box empty tells it to
    go on); once it works again it's `running` again. The words count only
    where they start their row, so code or a diff with them doesn't.
    An API error (no network, a 5xx) blocks the item at once with "API error
    in pane N: <the error>" (blocked kind `api_error`, "Blocked · API
    error"), with a note in the task log; the runner stays on. Answer it to
    try again (Send answer with the box empty tells it to go on), or go to
    its pane; once it works again it's `running` again. "API Error: 429 …"
    is a usage limit.
    None of these: the worker is idle without a report, and its idle clock starts
    (see Limits). Claude Code's footer is read too: "2 shells still
    running" (or "1 shell", or "· 2 shells" in its status line) puts
    "waiting on 2 background shells" on the item's running line in the
    panel and the drawer (`shells` in `queue list`), until the worker works
    again, reports, asks or exits. The idle clock still runs: a background
    shell has no time limit, and a stuck one is what the clock is for.
    An item file's own `sandbox_allow:` is checked the same way when it's
    marked ready and again as it starts (never your whole home, nor `/`): one
    that fails goes back to a draft, saying why, before any branch is made.
- **No human gate at a worker's start:** the worktree is marked trusted in
  the sandbox's throwaway copy of `~/.claude.json` (never the real file), the
  person's git identity (from the repo's git config, which may link outside
  home where a sandbox can't follow) goes in as `GIT_AUTHOR_*` /
  `GIT_COMMITTER_*`, and the main checkout's task folder is mounted
  read-only so the brief's task file can be read. The brief says never to
  invent an identity, how to add a fix item (`queue add --fix-of`), and that
  a report with uncommitted changes comes back to the worker.
  agy trusts folders by exact path (`trustedWorkspaces` in
  `~/.gemini/antigravity-cli/settings.json`; a trusted parent doesn't
  count), so each new worktree would stop an agy worker or reviewer at "is
  this folder safe?" with nobody there to answer. So the queue, just before
  it starts an agy worker or an agy reviewer (whatever the worker was), adds
  the item's worktree to that list: only the worktree cortlandd made for the
  item's branch beside the queue's repository, `<repo>.worktrees/<branch>`
  (never a folder a pane is in; a branch already checked out elsewhere
  starts there untrusted), and only when the repository's main checkout is
  already in the list (the same repository, so no new trust: an untrusted
  repository still asks). With it goes a `permissions.allow` rule for reading
  one file, `read_file(<worktree>/.git)`: agy asks before it reads any `.git`,
  trusted folder or not, and a worktree's is only a line naming its folder in
  the repository, where an agent looks when git fails. Nothing else is trusted for agy: a `task spawn
  --worktree` or `split --worktree` running agy outside the queue gets no
  trust from Cortland, and agy asks there as it would anywhere. It never
  creates the file, leaves alone one that doesn't parse, keeps every other
  key and entry, and writes it whole (temp file, then rename; through a
  symlinked file to where it points, so the link stays). What it added is
  listed, once the file is written, in
  `~/.local/state/cortland/agy-trusted.json`, and only those entries and rules are
  taken out again once their folder is gone (Accept, Drop, retry, `worktree
  remove`; a worktree removed from the window is caught at the queue's next
  agy start). Claude needs nothing of the kind outside the sandbox (it
  honors a trusted parent folder), nor Codex (it keys a worktree's trust to
  its main checkout).
  The queue's later workers and its reviewers open beside a worker's pane,
  but their worktree is made in the queue's repository (`worktree_repo` on
  the split, honored only from a caller outside any sandbox), never in that
  pane's current folder: a sandboxed worker could move into a folder holding
  a repository of its own, whose hooks `git worktree add` would run outside
  the sandbox.
- **Limits:** `timeout` is how long each run may spend running. It counts
  only the worker's own time: the clock runs while the item is running, and
  stops in checks, in review, and while blocked (waiting on the lead or on
  you). Each new run starts it at 0: a start, a send back, a resume (yours or
  an automatic one) and a retry. An automatic round after failed checks, or an
  answer to a question, carries the same run on. A worker's wait in line for
  the heavy-check permit doesn't count either: a `cortland-ctl verify --wait`
  from its own pane, until its checks start, it gives up (`check_wait`) or its
  caller goes. The time its checks run counts. The item stays running
  meanwhile, and the wait comes out of its clock as it ends (`running_since`
  moves later). Cortland keeps the clock on
  the item (`ran_secs`, what this run ran before now, and `running_since`,
  when its current stretch began), and the item's
  limit goes by that time. An item whose file sets no `timeout:` gets `[queue] timeout` (default
  `3h`; `0` or `off`: none); its own `timeout:` always wins.
- **A timeout is a pause:** past its limit, the worker's process is stopped
  (its pane stays, to read) and the item goes to review with "timed out after
  3h: the worker was stopped" and `timed_out: 3h`. Its conversation, worktree,
  branch and sandbox are kept. The drawer says "Timed out after 3h" and offers
  **Resume** (below), Accept and Drop (Send back and Retry too); its Needs you
  card has Resume first, then Accept. Resume carries
  on in the same conversation, the worker first reading that it was stopped at
  the time limit and should carry on; Send back resumes it the same way and
  then delivers your feedback. Either is a new run, with a full new limit.
- **Budget:** `budget_usd` stops the worker the same way once its cost,
  priced from its telemetry with the rate card, crosses it, and puts the item
  in review with the reason.
- **Idle without reporting:** a running item's worker whose turn ended
  without a report (and no usage limit, login to do, sandbox denial or API error) starts
  an idle clock. Working again (`busy`/`working`), a report, a question or its exit
  clears it. After `[queue] idle_timeout` (default `15m`, parsed like
  `lead_timeout`; `0` or `off` turns it off) of idling, the worker gets one
  message, logged to the task as `idle`: "Your turn ended <N> ago without a
  report. If you're waiting on something (a background command, a build),
  check that it's still making progress, and stop anything stuck or
  looping. Then report with cortland-ctl report, or ask with cortland-ctl
  ask." One such nudge a run (per worker, as the reviewer's reminder). Idle
  for `idle_timeout` again after it, with no report, the item goes to
  `blocked` with "idle without reporting in pane N" (blocked kind `idle`,
  "Blocked · idle without reporting"), and you're notified as for a prompt.
  The drawer shows the pane's text, Go to pane and a box to message the
  worker; once it works again (or you message it) it's `running` again.
  The clock lives in cortlandd's memory: a restart starts it over at the
  worker's next turn, so nothing is nudged at once after one.
- **Stale:** a dependency retried or dropped makes started dependents stale,
  and their workers are told to stop.
- **Picking the next item:** the first ready item, in panel order, whose
  dependencies are met and whose base can be decided. Dragging to reorder
  writes an `order:` field. No priority system in v1.
- **Worktree:** branch `queue/<id>-<slug>` created on its base (see
  Dependencies), then opened through the same path as `pane_split
  --worktree`, so sandbox rules apply unchanged. A retried item gets a fresh
  branch (`…-2`, `…-3`); the old one stays.
- **Ending a run:** accept, retry and drop close the pane and finish the
  task. Accept and retry remove the worktree folder if it's clean and leave
  it (noted in `worktree_note`) if not; drop removes it only with
  `--remove-worktree`. Branches always stay.
- **Item file:** the runner records `task`, `worker_id`, `branch`, `base`,
  `worktree`, `started`, `reported`, `checks`, `checked`, `checks_detail`,
  `reason`, `finished`, `worktree_note`, `accepted_by` (you, agent or lead) and
  `accepted_commit` (the commit accepted; a retry clears it),
  `fix_started` and `reviewed_commit` ("Fix with an agent"; a retry clears
  both, and accepting the fix's commits clears `fix_started`),
  and the review's fields (The reviewer). `queue show` and `queue list`
  add "behind main by N" from git.

## The reviewer

Delegating usually means another agent reviews; the queue's runner does too.
Once an item's checks pass (or the repo has none), the runner starts a
**reviewer**: a second worker in the item's task (role `reviewer`), in a pane
below the item's worker in the queue's tab, sandboxed like it and in the
same worktree. Its brief is the spec (the task's request) and what it's done
when, the base and branch, the checks' result, and how to give a verdict. It
reads `git diff <base>...<branch>` and the code, not the worker's report, and
mustn't change anything. It asks what happens right after the changed step
and, when that's quick with what's built, tries the situation you described
through to the end, not only the part that changed. That leaves no files or
processes behind and never touches your running Cortland. Its sign-off says
what it tried, or that it only read the change; trying nothing isn't a reason
for `send_back` or `needs_you`. From the moment its checks pass (while its
reviewer is still starting, too: `review_pending`) until its verdict, the
item stays in `review` but isn't yours yet: it's off Needs you, its station says "Being reviewed"
with no Accept or Send back, and `queue accept` / `queue send-back` are
refused (deciding then would race its verdict: it would land on an accepted
item, or its send back and fix items apply to work you approved). Once the
verdict lands it moves to Needs you with the sign-off (with `review:
suggest` the buttons are still yours there). The escape, behind the
drawer's ⋯ menu: **Decide without the reviewer** (`cortland-ctl queue
decide <id>`) stops the reviewer first (its pane closes; the task file says
"Review stopped: you decide without the reviewer." and its reviews list
"stopped by you"), and then the item is yours. A reviewer whose pane was
still opening closes as soon as it opens. With `review: off`, or when the
reviewer can't start, the item is yours as soon as its checks pass.

**With no window open** nothing can show the reviewer's pane, so the review
waits: "Waiting for a window to start its review in", still under review and
not yours (no Needs you, notification or verdict), across a `cortlandd`
restart or upgrade too. It starts by itself, once, when a window opens (once
the window has its worker's pane back, or after 10 seconds). A window that
closes while the reviewer's pane is opening counts as no window: the same
review waits, or starts in another window that's open. If that pane opened
all the same, even later, its reviewer is stopped. Decide without the
reviewer works while it waits; so do Drop and Retry, and none of them leaves
a reviewer to start later. Send back is refused until you decide without the
reviewer, as during any review. An item whose review was skipped for want of
a window before this ("The reviewer couldn't start: No window attached")
stays yours.

- **Who reviews:** the item's `review_by:` (or the stack plan's, as for
  `worker:`), else `[queue] reviewer`, else a reviewer at least as capable
  as the worker, from another family when one is installed (a weaker
  model's sign-off means little: it can't catch what it couldn't have
  written). A Claude worker (Opus, Sonnet, Haiku or bare `claude`) gets Neon
  via agy (`agy --model gemini-4-neon-medium -i`) if `agy` is installed,
  else Codex's top model (`codex`) if installed, else `claude --model opus`;
  a Codex or agy worker gets `claude --model opus` if `claude` is installed,
  else the third family if that is (a Codex worker Neon via agy, an agy
  worker `codex`), else `claude --model opus`. A Grok worker, or a command
  Cortland doesn't know, gets what a Claude worker does. Grok is never the
  default reviewer: name it yourself. Never a smaller model of the
  worker's family. Installed means on cortlandd's PATH or in
  `~/.local/share/mise/shims`, `~/.local/bin`, `/usr/local/bin` or
  `/usr/bin` (a desktop launch's PATH may lack them). Set `[queue] reviewer`
  to change it for every item.
- **One verdict,** with `cortland-ctl queue verdict <id> <verdict> "<text>"`,
  accepted only from that item's current reviewer's pane:
  - `accept`, with a sign-off of at most two sentences: what it judged, and
    any concern. What it ran goes in its list (What they ran). Before
    adding a fix item the reviewer checks for drift from the original task
    (a fix's brief names the item it fixes): an edge case that was there
    before, or a cleanup beside the goal, is a note in the sign-off, not
    another fix the PR waits for. Regressions and missed requirements are
    always flagged.
  - `follow_ups`: it passes, and what's left of the task becomes fix items the reviewer
    adds itself first (`queue add --fix-of <id>`), named in the sign-off.
    They start as drafts, or ready with `[queue] followups = "ready"`
    (only on a `follow_ups` verdict that's acted on: with any other verdict,
    or one not acted on because the reviewer changed the worktree, they stay
    drafts).
    `follow_ups` with no fix item added since the review started is refused:
    when all that's left is known already (Before a fix item is added), the
    verdict is `accept`, naming what has it.
  - `send_back`, with its feedback to the worker.
  - `needs_you`: only for a change of scope, a product choice, something it
    can't judge, or an interface change it can't see (no screenshots in the
    item's evidence folder, which its brief names).
  A question from the reviewer counts as `needs_you`; a report isn't a
  verdict (it's told so). If its turn ends without one it's reminded once,
  and the second time, or if it exits, the item is yours (`needs_you`).
- **How far it goes on its own:** the item's `review:`, else `[queue]
  review`:
  - `suggest` (default): the verdict is shown, and a send back's feedback
    fills the Send back box; you click.
  - `send_back`: a send back goes to the worker by itself (from the
    reviewer, logged as feedback) up to `[queue] max_review_rounds` reviews
    (default 2); the next one goes to the item's lead, else to you (A verdict
    for the lead, below). Accepting stays yours.
  - `accept`: also accepts on `accept` and `follow_ups`, unless the change
    weakens tests (below). Accept never
    merges: it lets the next phase start, so a stack can run overnight.
  - `off`: no reviewer.
  `needs_you` is always yours, with a desktop notification ("is yours to
  review"). A reviewer stopped at a prompt in its pane notifies too ("'s
  reviewer waits at a prompt"), but the item stays its until the verdict.
- **Weakened tests:** as a report goes to review, Cortland scans the item's
  whole change, from its pinned base (`base_commit`) to the branch's commit,
  with the Agents panel's rules for weakened tests and no others
  (src/riskscan.h: a test file deleted, a test skipped, only some tests run,
  fewer assertions; tests moved to another file don't count). What it finds
  goes in the reviewer's brief with file and line, and on the card, the
  review box and the drawer, whatever `review:` is. While there's any, an
  agent's `accept` or `follow_ups` doesn't accept the item: it's yours
  (`needs_you`), its text starting "It weakens tests, so its verdict
  (approved) isn't acted on.", then the sign-off and the findings (follow-ups
  stay drafts). The same when the scan couldn't finish: the base or the
  change can't be read, it's too big, git shows no lines of a code file
  (binary), or the commit reviewed isn't the one scanned. `send_back` and
  your own Accept work as ever. Each report (and each recheck) is scanned
  afresh, so a finding that's fixed no longer holds it. A spec whose work is
  to remove or thin out tests says `weakened_tests: allow` (per item, per
  phase, or for a whole plan): the findings still show, and an agent may
  accept them. It's yours to set, like `review: accept`: an agent's `queue
  add` or proposal leaves it out and says so, and it counts only as you
  approved it (Trust). An item with `merge_target:` merges its target in, so weakened
  tests that came with the target hold it too. `after_mode: checks` is
  unchanged: the next phase starts once checks pass, before any accept.
  Kept on the item: `weakened_scanned` (the commit), `weakened_found`,
  `weakened_note` (why not all of it was scanned), and that it's why the
  approval was held (`verdict_held`, What you're asked).
- **Read-only, checked:** its sandbox is the item's worktree, which it could
  write to, so as the review starts Cortland records the branch's commit
  (`review_head`) and the worktree's state (`review_tree`: `clean`, or a
  hash of each changed or untracked file the worker left; the files are in
  `reports/<id>.review-state.json`). If either differs when the verdict
  comes (new commits, a moved branch, files changed, added or removed,
  another checkout), the verdict isn't acted on in any mode: the item is
  yours (`needs_you`), its sign-off starts "The reviewer changed the worktree
  (1 new commit; modified: notes.txt), so its verdict (accepted) isn't acted
  on.", followed by what it said, and the task file says "For you: the
  reviewer changed the worktree (…)". Files git ignores (build output) don't
  count; anything else it leaves does.
- **What you're asked:** a review that's yours starts, on its card, in the
  review box and at the top of the drawer, with what to do, in words that
  need nothing else of the queue (`ask` in `queue list` and `queue show`,
  `queue::reviewAsk`):
  - "Does this look right to you?" when its worker left pictures, else "Is
    this OK to accept?".
  - Then by what the reviewer said: it approved it (look at the pictures, or
    look over the changes, then accept it or say what to change); it wants
    you to decide, with its own words; or nobody reviewed it. A send back
    keeps "Agent says send it back" and its feedback.
  - The pictures. The drawer has them there, and then not in How this was
    verified too; the card says "4 pictures to look at", which opens the
    drawer.
  - **Why you**, one line, only when an approval didn't count: it removes
    some of the project's automatic tests; Cortland couldn't check whether it
    does; its files changed while it was being reviewed; or its folder was
    switched to another version of the code. It comes from the item's fields,
    never from the text: `verdict_given` (what the reviewer said: `accept`,
    `follow_ups`, `send_back`, `needs_you`, or `none` when it gave no
    verdict) and `verdict_held` (`tests_removed`, `tests_unchecked`,
    `files_changed`, `other_checkout`). What was found, with its file, is in
    the full review.
  - **Read the full review** opens all of it in place, and Show less closes
    it. A lead's note that's cut short has a link of its own.

  Its status is "Waiting for you" and for how long; the whole run's time is
  in the timeline. An item reviewed before these fields says the work is
  finished, with the text it has whole behind the link.
- **A reviewer gone before its verdict** (it exited, its pane closed, or
  Cortland restarted: the first queue action for a repository after
  `cortlandd` starts finds reviews started before it whose reviewer's pane
  is gone) gets a fresh reviewer on the same review: the same round, from
  the diff and the snapshot the review started with, so nothing is resumed.
  It's logged in the task file ("The reviewer exited (code 3) without a
  verdict. A fresh reviewer starts on review 1 of <id>.") and recorded as
  `review_restarted: true`. Once a review: if that one goes too, or no
  reviewer can start (its task isn't loaded, review is off, its reviewer
  isn't approved), it's yours as before ("The reviewer stopped: Cortland
  restarted before its verdict.", "The reviewer's pane closed before its
  verdict.", "The reviewer exited (code N) without a verdict."; the
  replacement's adds "It was the fresh reviewer, …"). A reviewer you stop
  with Decide without the reviewer is never replaced. With no window open
  it waits for one, as a worker's resume does.
- **After the verdict** the reviewer's pane closes. A send back (yours or
  its) starts the worker's next round, and its next report gets checks and
  a fresh review (`review_round` counts on). Accepting or sending back
  while the agent still reviews is refused: Decide without the reviewer
  first.
- **Kept:** the item records `review_pending` (while its reviewer starts),
  `reviewer` (its worker id), `review_model` (the reviewer's model, as the
  sign-off names it), `review_started`, `review_round`, `review_head`,
  `review_tree`, `verdict`, `verdict_text` (the sign-off or feedback on one
  line) and `followups`, and for a verdict its lead gets `lead_asked`,
  `lead_delivered` and `lead_note`; a send back clears the verdict, retry clears them
  all, Decide without the reviewer clears the reviewer, its model and
  start, and a done item keeps its sign-off. Every verdict, whole, with its
  round, mode, model (`review_model`), follow-ups and what the runner did
  with it (`accepted`, `sent_back`, `for_lead`, or `for_you` and why), and
  what the lead did with one (`lead_sent_back`, `lead_accepted` or
  `lead_escalated`, with its text), goes in
  `.cortland/queue/reports/<id>.reviews.json` (`queue show`'s `reviews`) and
  in the task file: the review's start, the verdict with its text, the
  feedback it sent, and "For you: …".
- **Shown:** the verdict is the reviewer's call, kept apart from what
  happens next, so it reads the same whether the item comes to you or not:
  "approved", "approved with follow-ups", "send it back" or "needs you"
  ("accepted" is only ever an accept). While it's yours, the review card,
  the review box and the drawer say what to do about it instead (What you're
  asked). A send back is a strip in its colour with a mark, red ✕ "Agent
  says send it back", with its feedback under it, since you act on it (in
  the drawer it fills the feedback box under the strip instead). An approval's
  sign-off is behind the reviewer's line in How this was verified, with
  every other verdict ("Review 1 (opus) · approved · left for you"). The
  button it recommends is the filled one (Send back for a send back, Accept
  for an approval, neither for needs you). The Stack ready card's phases say
  "review (opus): approved".
- **How it was verified:** what Cortland ran, who reviewed it and what the
  worker reported are one summary (`verification`, src/queueverification.h),
  worked out by cortlandd so every client says the same. Closed it's a line,
  "5 checks passed · reviewed by Neon · 2 files", on the review card, in the
  review box and in the drawer. In the box and the drawer it opens to who
  did what:

      How this was verified
      Cortland ran
        ✓ 5 checks passed, 4 unchanged since last pass      Output
      Reviewer
        ✓ gemini-4-neon-medium approved 5fb73d5             Read review
        • The one new test, by itself: passed
      Worker reported
        • 2 files, and its report              Files · Read report
        • bin/test daemon: 674 passed                       Open
      Not shown
        • Worker: the new message was never seen failing

  The lines after an agent's first, and Not shown, are what it listed (What
  they ran); Open opens the file it named, as the evidence list does, while
  it's still there. Without a list there are none.

  In the drawer each link opens what it names under its line, and hides it
  again; in the review box Output lists the checks there and the rest open
  the drawer at it. What you should know before you accept is an
  **exception**, in the warning colour and in view when it's closed too:
  checks that failed or don't clear the work (with why and the next step),
  no checks in the repo, no agent review when one was due, weakened tests,
  uncommitted changes left behind, and commits accepted after the review.
  Each is said once on a surface: a card whose line starts with "Checks
  failed" doesn't list it again. Older items say only what was kept of them.

## The lead

The agent that planned a stack knows what was decided and why; a fresh
worker doesn't, and neither does the reviewer (on purpose: it reads the diff
with fresh eyes). So the planning agent is the stack's **lead**: its worker's
questions go to it first, and you read its decisions instead of relaying
them. Two roles, kept apart: the lead knows the intent and answers
questions; the reviewer checks the work.

- **Who leads:** `queue add` from an agent's pane makes that pane the lead of
  what it adds: the stack file and each item get `lead: <pane id>`. A plan's
  front matter `lead:` overrides it (a pane id or anything `pane` commands
  take: a name, a short id, a worker id), and `lead: none` opts out. Items
  you add (no agent in the pane, or a file dropped in the folder) have no
  lead. A fix item has its owner's lead, whoever adds it (its worker, its
  reviewer). From a sandboxed pane, `lead:` may only name that pane or none.
- **Its conversation:** beside `lead`, Cortland records the lead's agent
  conversation, `lead_conversation: claude:<session id>` (`codex:<id>`,
  `agy:<id>`, `grok:<id>`), on the stack file and each item (a fix item copies its
  owner's), and for a sandboxed lead its workspace (`lead_workspace`, its
  sandbox root). It comes from what Cortland launched the lead's pane with
  (`claude --resume <id>`, `codex resume <id>`, `agy --conversation <id>`,
  `grok --resume <id>` or `grok --session-id <id>`, as Session Recall's Resume starts them), else from the transcript the
  lead's own telemetry reports (Claude's `~/.claude/projects/…/<id>.jsonl`,
  Codex's rollout file, Grok's `~/.grok/sessions/…/<id>/updates.jsonl`), so a lead started as a bare `claude` has one too.
  A plan's own `lead_conversation:` is ignored. Unknown (no telemetry yet,
  agy started bare): none is recorded, and nothing follows.
- **It follows its conversation:** when a question comes and the lead's
  pane is closed, Cortland looks for another live pane running an agent it
  launched into that conversation, by the pane's launch argv only (a flag
  before `--resume`, as the approval shim adds, is fine). What a pane
  reports about itself (its telemetry, its hooks) never counts; a worker's
  or reviewer's pane of any task never matches; and a sandboxed lead's
  conversation matches only a pane sandboxed in the same workspace. With
  exactly one such pane, `lead:` moves to it on the stack and its unfinished
  items, "lead moved from pane <old> to pane <new>: same conversation" goes
  in the task file and the answers (`kind: lead_moved`, with `from` and
  `to`), and the question goes to it as usual. So a lead whose agent comes
  back in a new pane (Cortland restarted, its session resumed) keeps
  leading.
- **In the queue view:** a line under a stack's title says who leads it,
  `Lead: ● Plan search work · idle`: the pane's label and its agent's state, in
  the Agents panel's words and color. Tap it to go to that pane. In the sidebar
  it's the first line of an opened stack; a folded one stays on one line. An
  item's drawer has it too, a loose item's included (the list has none for
  loose items), and a finished one's, which only says "Lead closed" or "No
  agent in the lead's pane" once that's so.
  - **When questions come to you instead:** "Lead closed · questions come to
    you" or "No agent in the lead's pane · questions come to you", with
    **New lead** beside it (New lead, below; Change lead… when an older
    cortlandd runs the queue). A lead whose
    conversation is open in exactly one other pane isn't closed: the line
    names that pane, where the next question goes. Showing it moves nothing.
  - **No line** without a lead, or with nothing unfinished in the stack. When
    its items have different leads, it's the first unfinished item's.
  - The line follows the lead's pane: its state at once, and its pane closing
    or its agent ending within a couple of seconds.
- **In the pane headers:** a pane that leads something unfinished has a header,
  as a task's lead does, even alone in its tab: "lead · <the stack's title>"
  ("lead · 2 stacks" for more than one, and a loose item's own title). Its
  status counts what it leads in every repository's queue: "2 workers" (its
  items running, in checks, in review or blocked), "3 to start" with none of
  those (drafts don't count), or "1 waiting on lead" while a question or a
  verdict waits on it. Click the status for those in progress, each with its
  state: one goes to its worker's pane, or to the item in the queue view when
  that pane isn't open. A pane only another window has opens here too. A task lead's status lists
  its workers the same way. A pane that leads a task too has one header, the
  task's, with both counted and listed.
  - A worker's own header adds "led by <lead>"; click it to go to the lead,
    in whichever window it is.
    Nothing is added without a lead, or once the lead's pane is closed.
  - The header goes once nothing it leads is unfinished, or when another pane
    becomes the lead.
  - In the Agents panel, a queue worker is listed under its lead's row while
    the lead is in the list, saying all it does on its own. Its reviewer isn't: it answers to no lead.
- **Closing it:** closing the pane or tab of a lead whose agent is running
  asks first, and says what that means: "This pane leads 2 active workers",
  which ones keep running, and that their questions come to you instead. With
  nothing in progress it's "This pane leads work that hasn't started" (drafts
  don't count). To make it the lead again, resume its conversation in a new
  pane.
  - A task's lead says it too: its workers keep running, but nobody reads what
    they report; their reports stay in the task's file. A pane that leads both
    says both, with one count.
  - Closing a tab doesn't count the workers that close with it. With no other
    work led from there, it asks as for any tab.
  - With `confirm_close` off nothing is asked, except about unsaved edits.
    `cortland-ctl pane close` never asks.
  - Quitting can keep sessions, and a kept lead goes on leading: the quit
    prompt only adds how many of the agents lead queue workers, those with
    items only to start included.
- **What goes to it:** a worker's question (`cortland-ctl ask`), when the
  item has a lead whose pane is open and runs an agent. It's typed into the
  lead's pane as `<cortland from="<worker>" task=… queue="<id>" kind="question">`
  with the item, the spec's title, the whole question, and how to reply. The
  item is blocked and says "Blocked · on its way to the lead" until the
  lead's agent takes it (it starts its turn on it: `lead_delivered`), then
  "Blocked · asked the lead": no Needs you card, no notification (you can
  still answer it from the drawer first). It's typed only while the lead's
  agent sits at its prompt with nothing in its input box, never over text you
  typed there and never into a busy agent (see docs/cortlandd.md, "Outbox
  delivery"). If it waits 20 s on you (your unsent text in that box, your
  typing, a prompt there) or Cortland can't confirm the lead took it, it
  comes to you at once with why ("Not sent to the lead (pane …): …", or
  "Cortland couldn't confirm the question to the lead was sent: …"). Prompts in
  the worker's pane, sandbox denials ("sandbox denied: …" questions too),
  usage limits, API errors and a worker that isn't logged in are always yours.
- **When the lead is busy,** the question waits for its turn to end, however
  long that is, and is typed then. Several go one at a time, in the order they
  were asked: each is typed once the lead has finished the turn it spent on the
  one before. That wait isn't counted in the 20 s, even with text of yours in
  the box: the 20 s start when the turn ends. It does count toward `[queue]
  lead_timeout`, which runs from when the worker asked and is the one limit on
  how long a lead may take. If the lead begins a turn just after the question
  is typed, before Enter, Cortland presses Enter when that turn ends. If you
  typed there during that turn, it doesn't press Enter, and the 20 s on your
  text start when the turn ends.
- **When Cortland's own message is still in the box** (one it typed and
  couldn't confirm), that isn't your text. If no key was pressed there since,
  the next question goes: Cortland presses Enter on the leftover, waits for the
  lead to take it and finish that turn, then types the question, after any other
  message that was already waiting for that pane. If that Enter
  does nothing, a key was pressed there, or a later turn may have taken the
  leftover already, Cortland can't tell what the box holds, and the question
  waits on you as above.
- **Asked again before an answer:** the worker's new question replaces the one
  it waits on. If the lead has that one, it gets the new one too, with its own
  key, and `lead_timeout` starts over. If that one had come to you, so does the
  new one ("Not asked the lead: the worker's last question was already yours").
- **Its reply,** from the lead's own pane only (the item's recorded lead; its
  sandbox socket too), never the worker's or another pane's:
  - `cortland-ctl queue answer <id> "<answer>"`: what the plan settles. It
    goes to the worker as the drawer's answer box sends it (`from="lead"`),
    and the item runs again.
  - `cortland-ctl queue escalate <id> "<why>" [--reply "<reply>"]`: scope
    changes, product choices and anything the plan doesn't settle. The
    question is yours (a Needs you card and notification, as before; the card
    has "The lead escalated: <why>", cut short). `--reply` is the answer the
    lead proposes you send, apart from its reasons. Neither reaches the
    worker, and escalating approves nothing.
  - The question's message gives both commands with `--for <key>`, the
    question's own key: a reply that comes once the worker has asked another
    question is refused, not taken as that one's. Without `--for` (an older
    skill) the reply is for the question waiting now, as before.
- **On the card:** with a proposed reply, the item's Needs you card shows
  "The lead proposes an answer" and the start of the reply, and its button is
  **Review the lead's answer…**, which opens the drawer with the reply in the
  box. Otherwise the button is **Answer…**.
- **Deciding in the drawer:** the question, **The lead's advice** (the whole of
  it, what it recommends for each decision), and then your answer box, in that
  order. What the lead put after a line that says only `Background:` is behind
  **Show the background**. The advice is matched to the question by when it was
  asked, so an earlier question's never shows, not even when the worker asks
  the same words again.
  - **With a proposed reply:** it goes into the box once, if you haven't
    touched it, labeled "Proposed by the lead, not sent: edit it, then send".
    If you had typed something, yours stays and the reply shows above the box
    with **Use this reply** (**Put mine back** undoes that).
  - **With advice only:** **Edit the advice** copies it into the box to edit,
    and **Ask for a draft** asks for a reply (below).
  - Nothing goes to the worker until you press **Send answer**.
  - Your edits stay through refreshes, and when you open another item and come
    back (until Cortland closes). On a new question, a proposal you didn't
    change goes; what you wrote stays, marked as written for an earlier one.
- **Falls back to you** with the reason above the question when the lead's
  pane is closed and no other pane has its conversation, or runs no agent
  ("Not asked the lead: its pane is closed"), when more than one pane has
  its conversation ("Not asked the lead: its pane is closed, and 2 panes
  have its conversation": Cortland can't tell which leads), when its pane closes before it answers, or when it doesn't answer
  within `[queue] lead_timeout` (default `10m`: "The lead didn't answer within
  10m"). Once it's yours the lead can't answer it any more.
- **Unsent messages:** a message Cortland types into an agent's pane for an
  item (the question to its lead, the lead's or your answer to the worker,
  Send back's feedback, the notice that a proposal was added) that it can't
  confirm was sent may sit in that pane's input box. The item records it
  (`unsent`: which message, `unsent_pane`, `unsent_note`: why) and shows a
  Needs you card, "Unsent", naming the item and the pane, with Go to pane.
  Cortland never types that message again, and sends nothing more to that pane
  while it may be there, but for a question to its lead ("When Cortland's own
  message is still in the box", above; a question's own leftover also gives way
  to any other message): if the agent never got it, send it yourself.
  The note goes by itself once the pane's input box is empty again (you sent or
  cleared it there, or the agent took it), when the question is answered or
  asked again, or when the item moves on (for other messages, once its worker
  reports or it leaves the run). A question settled before Cortland pressed
  Enter gets no note.
- **Messages not typed yet:** feedback or an answer that waits 20 s on you
  shows the same card ("Waiting to type … It hasn't been typed yet"), which
  goes once it's typed or waits only on the agent.
- **When the pane's input box looks empty:** Cortland doesn't read the box; it
  goes by the keys pressed in the pane, and counts text as left there when it
  can't be sure (you deleted it a word at a time, say). For an unconfirmed
  message, the agent may also have taken it late: check its conversation.
  **Its input box is empty** (`queue_unsent_clear`) clears the note and lets
  mail go to that pane again: a message not typed yet is typed, once, when the
  agent is at its prompt. If text may have come into the box since you opened
  the drawer or pressed Go to pane, Cortland asks you to look again instead.
- **Logged and shown:** every answer, escalation and fallback goes in the
  task file and in `.cortland/queue/reports/<id>.answers.json` (`queue
  show`'s `answers`: `{by, kind, text, question, question_at, reply?, at}`); a retry starts the
  file over (the task file keeps them). The drawer lists them, "Answered by
  lead: …" with what was asked, and **Overrule…** sends your correction to the
  worker as "Correction from the person, overruling the lead: …"
  (`queue_overrule`, or `cortland-ctl queue overrule <id> "<correction>"`),
  logged in both too. Only while the item is running or blocked (the worker
  is on the answer): in review its report is in, so Send back carries a
  correction, and the drawer hides Overrule. The item keeps `lead` and `lead_conversation`, and while it's blocked
  `lead_asked` (when the lead was asked) and `lead_note` (why it's yours).

### A verdict for the lead

Once the reviewer has sent an item back `[queue] max_review_rounds` times by
itself, its next send back goes to the lead first, as a question does: the
lead knows what the spec was for, and settles what you'd otherwise ask it.

- **Which verdicts:** a `send_back` past the automatic rounds, with `review:
  send_back` or `accept`, on an item whose lead can be asked (its pane, or the
  one its conversation moved to, is open and runs an agent) and whose worker
  can take feedback. `needs_you`, an approval, weakened tests, `review:
  suggest` and an item with no lead come to you as before.
- **What it gets:** one message, `kind="verdict"`, delivered as a question is
  (it waits for a busy lead): the item, the round, how to reply, the worktree
  and branch, the reviewer's whole verdict, what each round before it said and
  what was done with it, and the worker's report. Meanwhile the item says "With its
  lead": no Needs you card, no notification. You can still accept, send back
  or drop it from the drawer; what you do wins, and the lead's late reply is
  refused.
- **Its one reply,** from its own pane, with the key the message gives:
  - `cortland-ctl queue send-back <id> --for <key> "<feedback>"`: to the
    worker, as your Send back; the next report gets a fresh review.
  - `cortland-ctl queue accept <id> --for <key> "<why>"`: only with `review:
    accept` ("Accepting <id> is the person's: escalate it." otherwise), at
    the commit that was reviewed, and never with weakened tests the spec doesn't
    allow. Recorded as `accepted_by: lead`.
  - `cortland-ctl queue escalate <id> --for <key> "<why>" [--reply
    "<feedback>"]`: the review card is yours, with **From its lead** (its note)
    under the reviewer's verdict, and the feedback it proposes in the Send
    back box, marked as the lead's. Nothing goes to the worker until you send it.
- **How often:** the lead may send back as many times as the reviewer did by
  itself (`max_review_rounds`, counted in the run's review history; every
  review counts in `review_round`, whoever sent it back). After that the next
  verdict is yours, with the lead's last note.
- **Falls back to you** as a question does, saying why: no reply within
  `[queue] lead_timeout`, its pane closed, the message couldn't be typed, or
  the worker couldn't be resumed for its feedback (kept for your Send back).
- **Change the lead** hands a verdict the old lead still has to the new one,
  with a new key, or to you with `none`.

### Change the lead

The lead is yours to hand on: **Change lead…** in the drawer's ⋯ menu, or
`cortland-ctl queue set-lead <item-or-stack-id> <pane>`, never from an agent's
pane. The pane is anything `pane` commands take (an id, a short id, a name),
or `none`. It must be open, run an agent, and not be a worker's or reviewer's
pane of any task (the menu lists only those that may lead, and None).

- **What moves:** `lead:` on the stack and each of its unfinished items (an
  item names its stack; a loose item, itself), with the new pane's
  `lead_conversation` (and `lead_workspace`), as when the lead follows its
  conversation. Done and dropped items keep theirs. The first lead's
  conversation, where the work was planned, stays beside it as
  `lead_discussion`, whoever leads next: it's never overwritten, and a plan's
  own is ignored. With none, `lead_conversation` is that discussion.
- **Logged:** "lead moved from pane <old> to pane <new>: set by you" in each
  moved item's task file and answers (`kind: lead_moved`, `by: you`, with
  `from` and `to`).
- **Questions:** one already waiting on the old lead (`lead_asked`) is asked
  of the new lead, since the old one can't answer it any more; with `none`
  it's yours ("Not asked the lead: you set the lead to none"). One that had
  already come to you (it fell back, or the lead escalated) stays yours.
  From then on, with `none`, every question is yours.

### New lead

When a lead is gone, **New lead** on its line (on the stack and in the drawer)
starts an agent that reads the original discussion and the items, then leads
them. It's yours to press, never an agent's.

- **What it leads:** everything unfinished in this repository's queue that the
  closed lead led, whichever line you pressed, and nothing else.
- **What it reads:** a brief with each stack's intro and each item's spec,
  state, answers and report (those stacks' finished phases too), and the
  original discussion: what you and the first lead said (`lead_discussion`),
  with workers' questions and without tool calls or their output. Over 400,000
  characters, its first 100,000 and last 300,000 are kept, with a line that says
  how much was left out. Cortland finds the discussion by its id in Claude's,
  Codex's, agy's or Grok's own folders and follows no link out of them. Without it (its
  log is gone), the agent reads the items alone.
- **How it starts:** in a tab named "Lead", in the repository, with `[queue]
  worker`'s command. A sandboxed lead's successor is sandboxed in the same
  workspace, or doesn't start; it's given a discussion only if that was held in
  that workspace. The agent is told to change nothing, to end with a short
  summary, and to escalate what neither the discussion nor the items settle.
- **The line** says how far it is: "New lead · gathering the discussion…", then
  "New lead · reading the discussion and 3 items · 20s" ("reading 3 items"
  without the discussion), which goes to its pane when tapped, then who leads,
  as above. If it needs you while it reads, the line says that instead. If it
  couldn't start, "Couldn't start a new lead: " and why, with New lead again.
- **Questions:** it has the lead as soon as its agent runs, as Change lead…
  gives it, so one that waited on the old lead goes to it, once its first turn
  ends.
- **Its files**, the brief and the discussion, are in cortlandd's state folder
  (`~/.local/state/cortland/leads`), readable by you only. They're removed when
  its pane closes, and any left over when cortlandd starts.

### Ask an agent

A question that's yours (no lead, the lead escalated, or it fell back to you)
can still be one an agent could settle. The drawer offers it by what there is
to go on; whatever you ask for, you edit the draft and send it with Send answer
as usual. Nothing reaches the worker until you do.

- **Ask an agent**, beside the answer box: when there's no advice or draft for
  the question (no lead, or it couldn't be asked or didn't answer).
- **Ask for a draft**: when the lead gave advice but no reply to send.
- **Get a second opinion**, in the row's ⋯ menu: once there's advice or a
  draft. It always asks a new agent, never the lead; the advice, the earlier
  drafts and what's in your box stay, and its draft shows beside them.
- While the lead has the question, or an agent drafts, none of these: the
  drawer says who has it. When the lead answers the worker itself, the item
  runs again and there's nothing to do.

How it works:

- **Who drafts:** the stack's lead, when its pane is live and runs an agent,
  or the one pane its conversation moved to (as for a question, above: `lead:`
  moves there). It gets `<cortland from="the person" task=… queue="<id>"
  kind="draft">` with the answers so far and the question. Otherwise
  Cortland opens a new agent pane below the worker's: `[queue] worker` (not
  the item's `worker:`; refused when it's Grok, as a drafter always runs
  sandboxed), sandboxed, in the item's worktree, as a worker of the
  item's task (role `drafter`). Its brief, `.cortland/queue/reports/<id>.draft/brief.md`
  (read-only in its sandbox), holds the stack's intro, the item's spec, the
  earlier phases' specs and reports, the answers so far, and the whole
  question, with the worker's own proposal when it makes one.
- **What it's told:** read the code if needed, change nothing (no edits,
  commits, checkouts), and reply exactly once, with
  `cortland-ctl queue draft <id> "<answer>" --why "<one or two lines>"`, or
  `cortland-ctl queue draft <id> --yours "<why only you can decide, and the
  trade-off>"`.
- **Only from the pane asked, only while it waits:** `queue draft` is accepted
  only from that pane (the lead's, or the one Cortland opened), only while the
  item is still blocked on that same question and it's yours, and only once.
  It doesn't unblock the item and doesn't reach the worker.
- **In the drawer:** while it drafts, "Asked <agent> to draft an answer"; a
  pane that closes without drafting says so, and you can ask again. The
  draft goes into the answer box (an empty one; what you typed stays, and
  **Use this draft** swaps it in), labeled "Drafted by <agent>: edit it, then
  send", with its reasoning below ("Why: …"). A `--yours` reply puts nothing
  in the box: "<Agent> says it's yours to decide: …". A pane Cortland opened
  closes once its draft is in.
- **On the card:** the item's Needs you card shows the newest reply too:
  "Drafted by <agent>: edit it, then send", the draft (its start, when it's
  long) and "Why: …"; or "<Agent> says it's yours to decide: …". While one is
  asked it says "Asked <agent> to draft an answer", and "<Agent>'s pane
  closed with no draft" if none came, under an earlier reply if there is one.
  **Answer…** opens the drawer with that draft in the box, unless you've
  written something there. A draft takes the place of the lead's proposed
  reply on the card. Only `queue_show` has drafts and the lead's advice, so the
  shown panel asks for them after each `queue_list`, for the questions that
  are yours.
- **Logged:** the draft goes in the task file. Sent with the draft in the box
  (edited or not), your answer goes in the answers as `{by: "you", kind:
  "answer", drafted_by: "<agent>", text, question}` ("lead", or the worker
  command's short name: "claude", "opus"), and the drawer lists it,
  "Answered by you, drafted by …". It isn't the lead's answer, so it can't be
  overruled. Once the item runs again (answered, or the worker reports), the
  request ends and a pane Cortland opened for it closes.

## Resume

A worker's session can end before it reports: Cortland restarted, its pane
closed, or it was stopped at its time limit ("Limits" above). When Cortland knows the worker's conversation it resumes it by itself
(below); otherwise, or past `auto_resume`, its item goes to review ("the
worker's session is gone: …"), and Retry starts over on a fresh branch, or
**Resume** brings the same worker back where it left off.

- **By itself** (`[queue] auto_resume`, default `2`; `0` turns it off): a
  running item whose worker is gone (its pane or tab closed, `task close`,
  a restart: every way the runner notices one) is resumed as Resume does
  below, without going to review, up to `auto_resume` times a run
  (`auto_resumes` on the item; a retry starts it over, a send back doesn't).
  The resumed worker first reads "Your session ended before you reported
  (<why>), and Cortland resumed it. Carry on where you left off: queue item
  <id>, "<title>". Report with cortland-ctl report when done." The task file
  says "Resumed <id>'s worker (was <worker>) automatically, 1 of 2 this run,
  …" and the answers have it (`kind: resume`, `by: Cortland`, `automatic:
  true`). Past the cap, with no conversation (or none Cortland can resume),
  with its worktree gone, or if the resume fails, it goes to review as
  before with the reason, plus "; resumed N times already" when it was (or
  "; resuming it failed: …"). With no Cortland window open nothing could
  show its pane, so it waits, still running, and resumes once a window
  attaches (the task file says "it resumes once a Cortland window is
  open"), as the runner's starts wait for one.
  While it runs, the panel says so after the time, which the resume started
  over: "Working · 2m (1h 04m in all) · Recovered once" ("twice",
  "3 times"), after any background shells. A narrow panel's rows say only
  "Working"; the drawer has the whole line, and under it that Cortland resumed the worker's
  conversation, how many times, and that the timer measures the current run.
  Your own Resume and a replaced reviewer don't count.

- **Recorded:** each run's worker conversation, `worker_conversation:
  claude:<id>` (`codex:<id>`, `agy:<id>`, `grok:<id>`), as the lead's is: from what Cortland
  launched its pane with, else from the transcript its own telemetry reports
  (so a bare `claude` or `grok` worker has one once it has run a turn; a bare `agy`
  hasn't). Sandboxed, its workspace too (`worker_workspace`). The reviewer's
  likewise (`reviewer_conversation`, `reviewer_workspace`). `queue show` shows
  them; a retry clears them.
- **Resume** (the drawer's button beside Retry and Drop, or `cortland-ctl queue
  resume <id>`, never from an agent's pane): for an item in review or blocked
  whose worker's session is gone, or that timed out (its ended pane may still
  be on screen). A new worker of the same task and role, in
  the queue's tab, launched with its worker command's resume (`claude … --resume
  <id>`, `codex … resume <id>`, `agy … --conversation <id>`, `grok … --resume
  <id>`) in the item's
  worktree and branch, sandboxed as before. The first thing it reads:
  "Cortland restarted and your session ended. Carry on where you left off:
  queue item <id>, "<title>". Report with cortland-ctl report when done."
  After a timeout it reads instead "You were stopped at the queue's time limit
  (3h for a run), and the person resumed you. Your worktree and conversation
  are as you left them: carry on where you left off: …". The item runs again
  (a new run: its timeout clock starts at 0), and the resume goes in the task
  file and the answers (`kind: resume`).
- **Its name:** the resumed worker's pane is named for the item (`q7k2m`), as
  the first one was. The previous worker's pane may still be on screen after
  its process ended; it gives the name up to the new pane (cleared there),
  rather than the resume failing with "Another pane is already named". The
  window and cortlandd agree on what holds a name: a live pane does, a pane
  whose process has exited doesn't, and neither does the pane a new one
  replaces (the resume's `replaces`, the item's previous worker; never from a
  sandboxed pane). A name an unrelated live pane holds still refuses, with
  that pane's short id: "Another pane is already named "q7k2m" (#482)".
- **Send back** to an item whose worker is gone, or that timed out, resumes it
  as above, then types your feedback into it, rather than refusing; a
  reviewer's send back too.
- **Feedback that can't be delivered** (no worker running, and none could be
  resumed: refused up front, or the resume failed) is never dropped. Send back
  fails with why, plus "Your feedback wasn't delivered: it's kept on <id>, and
  Send back fills it in to try again."; the text is kept in
  `reports/<id>.unsent.txt`, `queue show` gives it as `unsent_feedback` while
  the item is in review, and the drawer's and review box's feedback field is
  filled in with it. A Send back that reaches a worker clears it, and so does
  a retry. A reviewer's send back that can't be delivered is kept the same way
  and goes to you.
- **An older Cortland still running:** after an install, `cortland-ctl` can be
  newer than the running `cortlandd`, which then doesn't know `queue resume`.
  When Cortland answers "Unknown command", `cortland-ctl` asks it its build
  (`ping`'s `build_id`) and, if that isn't its own, says "The running Cortland
  (build …) is older than this cortland-ctl (build …) and doesn't know
  queue_resume. Restart Cortland (quit it and open it again) to run the version
  you installed." instead.
- **Not offered** when its conversation is unknown, its worktree or task is
  gone, or a sandboxed worker's recorded workspace isn't its worktree: the
  drawer hides Resume, `queue resume` and Send back say why, and Retry and Drop
  work as before.

## cortland-ctl

```
cortland-ctl queue add "<spec>" | --file spec.md  [--title T] [--after q…] [--after-mode accept|checks|merged]
                                                  [--paths file[,folder…]]
                                                  [--worker CMD] [--ready]
                                                  [--fix-of q… [--test T[,T…]] [--distinct WHY | --uncertain WHY] [--check]]
cortland-ctl queue propose <plan> | --file plan.md   # a plan for you to preview and add (agents' panes too)
cortland-ctl queue proposal add <p…> [--mode check|signoff|overnight] [--worker CMD] [--review-by CMD]
                                [--review R] [--after-mode accept|checks|merged] [--unsandboxed]   (yours)
cortland-ctl queue proposal change <p…> ["<what to change>"] | discard <p…>              (yours)
cortland-ctl queue list [--state S] [--stack s…] [--refresh] [--json]
cortland-ctl queue list --all [--json]     # every repository with open work (not from sandboxed panes or queue workers)
cortland-ctl queue show <id> [--refresh]
cortland-ctl queue overlap [id] [--json]   # what else touches the same files, and what to do (advice only)
cortland-ctl queue why <id> [--json]       # why its checks came to what they did, and what's next
cortland-ctl queue recheck <id>            # in review: its checks again, worktree as it is (not from agent panes)
cortland-ctl queue update <id> [--expect-head C --expect-onto C]
                                           # as queue why offers: onto its base branch, then recheck (not from agent panes)
cortland-ctl queue integration [stack|id] [--refresh] [--json]   # each PR's next step, in words
cortland-ctl queue audit [stack|id] [--json]   # whether everything accepted reached origin's default branch
cortland-ctl queue check-merge <stack|id> [--wait|--cancel]   # its checks, combined with its target (not from agent panes)
cortland-ctl queue ready <id|stack>        # draft → ready      (not from agent panes)
cortland-ctl queue unready <id>            # ready → draft, before it starts: Move to draft (not from agent panes)
cortland-ctl queue accept <id>             # review → done      (not from agent panes)
cortland-ctl queue send-back <id> "<feedback>"                  (not from agent panes)
cortland-ctl queue decide <id>             # stop the agent reviewing it: it's yours (not from agent panes)
cortland-ctl queue resume <id>             # review|blocked → running: its gone worker, in its conversation (not from agent panes)
cortland-ctl queue retry <id> [--unsandboxed]  # review|blocked|stale → ready
cortland-ctl queue allow <id> <path>       # after "sandbox denied": allow <path>, run it again (a host: allow_hosts in config.toml, then retry)
cortland-ctl queue drop <id|stack> [--remove-worktree]
cortland-ctl queue start | stop | status
cortland-ctl queue verdict <id> accept|follow_ups|send_back|needs_you "<text>" [--claims <file | ->]
                                           # the item's reviewer only, from its pane
cortland-ctl report "<report>" [--claims <file | ->]   # the item's worker (--claims: What they ran)
cortland-ctl queue answer <id> "<answer>"  # the item's lead only, from its pane
cortland-ctl queue escalate <id> "<why>" [--reply "<reply>"]   # the item's lead only: the question is yours,
                                           # with the reply it proposes (both take --for <key> after the id)
cortland-ctl queue send-back <id> --for <key> "<feedback>"   # the item's lead only, on a verdict it was sent;
cortland-ctl queue accept <id> --for <key> "<why>"           # accept only with review: accept (or escalate it)
cortland-ctl queue overrule <id> "<correction>"   # yours: correct the lead's answer
cortland-ctl queue draft <id> "<answer>" --why "<why>"   # the pane asked to draft only (Ask an agent)
cortland-ctl queue draft <id> --yours "<why it's yours>"  # …: it's the person's to decide
cortland-ctl queue … --repo <path>         # that repository's queue, not this folder's
                                           # (a sandboxed pane: only its own)
```

The protocol actions (`queue_add`, `queue_list`, …) go into `docs/protocol.md`
so the Mac app can implement the same wire format later. File format and
actions stay identical across both. Mac parity isn't part of this
experiment.

A `cortland-queue` skill (like `cortland-panes`) teaches a planning agent to
write good specs and stacks and `queue propose` them for the person's preview,
and teaches a worker when to ask and when to add a fix item. Cortland installs
it beside `cortland-panes` for every agent integration (README, Shipped
skills).

## Queue panel: the tracks view

**Approved design:** the clickable mock at
https://claude.ai/artifact/33Mqj3RX37fQ9bdjgnDym1 (Catppuccin colours, taken
from the Omarchy theme). Build to that mock. It replaces the list layout
sketched below where they differ.

- **Proposed plans** above everything else: an agent's proposal as its
  preview (Proposed plans), with Add, Change and Discard.
- **Needs you** strip at the top: a ready stack's card first (Stack
  ready), then review and blocked items as a few large cards with their
  actions (Accept, Send back, Diff / Answer).
- **The rail's Queue badge** counts what needs you: items in review, blocked
  or stale, Stack ready and Ready for PR cards, and proposed plans, in every
  repository. A card
  whose PR is open, or that a draft fix holds, isn't counted.
- **Ids and PR numbers:** you talk about work by id, so the panel shows it.
  The line under a station's, a fix's or a finished phase's title starts with
  its id, then its PR and its current step, with the step's own time and the
  whole item's ("q9z7u · PR #37 · Fixing what the reviewer found · round 3 ·
  2m (1h 16m in all)"; The timeline). The sidebar has only the step, with the
  rest as its tooltip, but all of an accepted item's status that waits for its
  base. The PR is its stack's, or the loose
  item's. A card's first line has them too: "Review · q9z7u · PR #7 · Search
  sort", "Stack ready · s1abc · one PR onto main", "PR #7 open · s1abc · onto
  main", and the card's words below it then say only "PR". A track's count
  starts with the stack's id ("s1abc · 2 of 3 phases done", "s1abc · 2/3" in
  the sidebar), a stack in Past runs has it after its title, and a phase dot's
  tooltip is "<label> · <id> · <status>". Titles never change.
- **Tracks:** one quiet line per stack, with stations for items. A filled
  green dot is done, a ring is review or blocked, a pulsing blue dot is
  running, a hollow dot is waiting or ready, and a dashed dot is draft. A fix
  item branches off the station it fixes on a dashed spur, and a fix of a fix
  off that fix, at any depth, each once. A fix of a dropped fix hangs off what
  that one fixed; with its phase dropped (or fixes that fix each other), it's
  a stop of its own, without a phase number. Each track's header has a
  progress bar over phases and fixes, counted as the stack's card counts them
  (Stack ready): fixes at any depth, dropped ones left out. The track stays
  while any of them is open, a fix of a fix alone included. A fix titled only
  after its owner ("Fix: <title>", "Fix: Fix: …") shows the first sentence of
  its spec instead, or, without one, which fix it's for; its record keeps its
  title. Loose items get their own row. A loose item's
  fixes hang right under it on dashed spurs, at any depth (a fix of a fix
  under that fix), each with its title, status, drawer and Mark ready or
  Move to draft, and nowhere else (the sidebar: Fixes in the sidebar, below). An accepted item stays there, not yet in
  Past runs, while a fix under it is open; the row's count leaves it out. So
  does one that waits for its base to have a PR, counted apart: "2 open · 1
  waiting for a PR".
  A fix whose owner is gone, dropped or in a stack shows as an item itself.
  Dragging a loose item takes its fixes along.
- **Detail drawer** slides in from the right (no modal): id, stack, title and
  the current step; then what needs you, open (a question with its answer box,
  a review's verdict with the feedback box and Accept and Send back, warnings,
  its PR's next step); then the timeline (The timeline). Under it the long
  text, each a closed row that opens on a click: Original request (the spec),
  Done when, and How this was verified, with the checks, the reviews, the
  evidence and the report inside (see "How it was verified"). A link to one
  (the review box's Files, Read review) opens it. Last its fixes, its
  lead's answers, its worker, branch, base and after, and the other actions
  for its state. **Risk warnings**
  lists what the risky change alarm has for the item's worker, as the Agents
  panel shows it; you ignore one there.
- **Past runs** under the tracks, folded until you open it (its header
  counts them): finished stacks (every phase and fix done or dropped) and
  loose items done (with no fix under them still open) or dropped, newest
  first by when they finished. Each run
  shows its title, phases done (and dropped), fixes and date; full width
  (the pane) also lists each phase with its agent review, who accepted it
  and the reviewer's sign-off, its fixes under it, the branch left for the
  PR (a tap copies it) and the PR once Open PR made or found one (kept on
  the stack, or the loose item, as `pr:`). In the sidebar a run opens to
  that list on a tap. A phase or item opens the drawer read only: its timeline and its
  record (when it was accepted or dropped, and by whom, the PR, spec,
  report, evidence, reviews and checks) with no Start, Accept, Send back,
  Add fix or Drop. Showing them asks git nothing: `queue_list` skips the
  per-item git it does for open items (how far behind, the diff's size)
  for items of a finished run. See "Past runs and retention".
- No boxes or gridlines on the tracks. The accent colour appears only on
  what needs you. Small motion: running pulses, the drawer slides.
- The same component in the sidebar at narrow width (tracks shrink to one
  line per stack) and full width as a pane.
- **Fixes in the sidebar** are one line, not a row each: under a loose item,
  a folded track or, once it's opened, each phase, a dot and "1 fix open",
  "3 fixes open · 1 needs you", "1 fix needs you" or "2 fixes done" (in the
  colour of its state when one needs you; a fix its agent reviewer or its lead
  has isn't yours yet). Hovering lists the open ones with their status. A tap
  opens the item they're under in the drawer; on a folded track, the phase of
  the fix that needs you, else of the one running, else of the first open. A
  track's dots and its n/m are its phases there, and the count's tooltip has
  the fixes too.
- **Fixes in the drawer:** an item's drawer, at both widths, lists its fixes
  under those rows, each fix of a fix set in under that one, with its id,
  status, when a draft would run, and the actions for its state: Mark ready,
  Move to draft, Review, Answer…, Retry, Open diff. A fix's title opens its
  own drawer, with the rest (Drop, its spec, report and checks). From Past
  runs the list has no actions.
- **The sidebar's cards are short:** title, a status line, the buttons. Why a
  PR stands where it does and what remains are the headline's tooltip (shown,
  in two lines, where there's no button to say what's next), as is why a draft
  holds its stack; the phases and the done fixes are counted, not listed,
  except a phase's exceptions ("Phase 2: Uncommitted changes left in its
  worktree"). A preview's result, conflicting files and failing checks always
  show. The drawer and the pane have all of it.
- Where the sidebar is too narrow
  for a line (its default 240 px, less with larger text), the line grows
  instead of drawing over itself: + Add goes under the runner's button, Mark
  ready goes under the row's status, and a track's title gets its own line and
  its dots wrap. A title that's still cut off is whole in its tooltip.
- **Open and double-click:** Open, on a blocked item's card and in the drawer,
  shows the item's worker and reviewer side by side. One already in a tab
  stays there and the other joins it; with neither in a tab they get one,
  "Queue · <title>". Double-clicking an item's row does the same, in the
  sidebar (a folded stack's line stands for its current phase) and full
  width. A single click opens the drawer, which covers the row: on a row with
  something to open it waits out the system's double-click interval first.
  "Go to pane" stays where the drawer means one exact pane: an unsent message
  or a worker to look at or answer there.
- **Empty and first-item states** (`docs/design/queue-empty-states-mock.html`):
  an empty queue shows one centred message with "Plan work with an agent"
  (the primary action; Plan work with an agent), "+ Add item" under it, and
  the other ways in (ask an agent in any pane, drop a .md), and no runner
  control or counts. The
  runner, the counts and the Needs you and Tracks sections appear only once
  there's something in them. The sidebar's title bar is one row (QUEUE,
  the repo, and the icon that opens the full-width page); with items, one row holds
  Start/Pause runner and + Add. A repo without checks gets one muted note,
  "No checks set up" (what that means is its tooltip), with "Set up checks →" (opens `.cortland/verify.toml`,
  writing a starter when there's none); the `done_when` rule is explained
  only when marking an item ready is refused for it.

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
  - Ready, not started: Move to draft (beside it on its track, and in the
    drawer), Edit, Drop.
  - Running: Open.
  - Blocked: the question inline with an answer field, Open.
  - Review: Open diff (Changes panel on the worktree, against its base),
    Check output, Accept, Send back, Add fix, Retry, Drop.
  - Stale: Retry, Drop.
- Header: "Start runner" / "Pause runner", `n running / max`, "+ Add" (opens
  a spec from a template). While paused with ready items: "Runner paused · N
  ready items wait"; ready items say "Waiting for the runner",
  and the drawer has its own Start (the sidebar's drawer covers the header).

### The timeline

An item's drawer shows its steps in order, each with how long it took, so you
can see where the time went and why it went round again:

    Fixing what the reviewer found · round 3 · 2h 19m so far

    ✓ Worker finished its work                       50m
        22m of it running tests
    ✓ Checks passed                                  <1m
    ✕ Reviewer sent it back                           1m
        A question reaches you while the lead is still working.
    ✓ Worker fixed it                                18m
    …
    ● Worker is fixing it                            12m
        Running tests · 6m
    ○ Checks
    ○ Review

- **The marks** are drawn, not characters, in the theme's colors, and a thin line
  joins each to the next. Done is a filled circle with a check. Failed or sent
  back is one with a cross. What goes on now is a dot in the item's color with a
  soft ring that pulses slowly, still when the desktop asks for less motion (from
  Qt 6.12 on) or the drawer isn't showing. What's to come is a hollow ring, a wait
  a muted dot, and earlier rounds a chevron; opened, their steps are indented, with
  a line of their own. They grow with the sidebar's text size. Where there's no
  room beside a step's text for its time, the time goes under it.
- **What goes on now**, on its row, its card, the drawer's headline and in
  `cortland-ctl`:

      Working · 12m
      Working · running its checks · 4m (16m in all)
      Running the checks · 4m (34m in all)
      Being reviewed · 2m

  "Working" is a worker's first turn, its own testing included; a later one says
  what's being fixed. From the second round on they say which: "Running the
  checks · round 2 · 4m (1h 16m in all)". The brackets have the whole item's time.
- **"Running the checks"** is the queue's own run, after the worker reported.
  While the worker runs them itself with `cortland-ctl verify` in its turn, it
  says **"Working · running its checks"**, in a later round too, in place of
  what's being fixed.
  That starts when the run gets its checks slot (a narrowed one needs none), its
  time is that run's, and the words go back to what they were when it ends in any
  way, or when the worker's `verify --wait` is stopped. The item stays `running`,
  and the
  worker's own checks are no step of their own: they're part of its turn, with a
  live line under it. This comes from cortlandd, which runs them, not from the
  agent's hooks, so it's there for Codex too.
- **"Running tests" and "Building"** are said there too when a worker runs them
  directly, as its agent's hooks tell: "Running tests · 6m", with that run's time,
  and back to what they were when it ends. Reading, editing and the rest stay
  "Working", so rows don't flicker. A run its agent put in the background isn't
  seen until the agent's turn ends and it lists what still runs.
- **How far the checks are** is in the drawer, under the step going on: "3 of 5
  passed", or "3 of 5 passed · 1 failed" once one has. On its own for the queue's
  run; for the worker's, "Running the checks · 3 of 5 passed · 4m". Rows and
  cards don't have it, and it's left out when it isn't known (a window from
  before cortlandd ran a worker's checks runs them).
- **Steps:** the worker's turns, its checks (passed, or which failed), reviews
  and their verdict, questions and who answered, retries, restarts and stops,
  and accepted. A wait (for a checks slot, a window, the lead, you, or the item
  it's after) is a step of its own from a minute on, and isn't counted in the
  worker's, the checks' or the review's time. The wait of the worker's own checks for a slot
  comes before the turn it was in.
- **Why it went back** is the first sentence of the feedback, at most two lines.
  A reviewer's brief asks for one that says what's wrong plainly, for someone
  who hasn't read the code. The step opens to all of it; checks open to each
  check with its time, a worker's finished turn to its report, a question to
  the question and its answer.
- **What the worker is doing** is a line under its step, live: "Running tests ·
  6m", "Building", "Reading the code", "Editing files", "Running a command",
  "Using a tool" or "Thinking"; "Running the checks" in place of these while its
  own checks run. The rest comes from the agent's own hooks
  (protocol.md §7.7), and the command itself is never shown or kept. An agent
  that doesn't say has no line, and neither does one that needs you or whose
  turn ended. Codex workers show no other line for now, nor their time in tests: Cortland
  has no hook for the end of Codex's tools, so a line would outlive the tool, and
  adding one is a hook each person must trust in Codex's `/hooks` first.
- **Time in tests:** a worker's finished turn says how much of it ran tests
  ("22m of it running tests"), from a minute on, waits for a slot left out. Not
  when some run's time isn't known: its end was missed, or it ran in the
  background.
- **Rounds** count what the reviewer, the lead or you sent back. Checks that
  failed and went back by themselves don't start another. Past eight steps the
  earlier rounds fold into one line ("2 earlier rounds · 1h 10m") that opens.
- **Where it comes from:** cortlandd builds the list (`src/queuetimeline.h`) and
  `queue show` returns it as `timeline`; `queue list`'s items have the step
  that's going on as `step`. The panel's rows, cards and drawer say it from
  those. The times are in `.cortland/queue/reports/<id>.timeline.jsonl`, a line
  each time the item moves on (and one for each test run of its worker's: when,
  never what), so they survive a restart and a retry; the texts
  are the task files', the kept checks' and the reviews'. For an item from
  before that file, the steps come from those alone, and a time they don't have
  is left out.

**The same words elsewhere.** The Agents panel says what every agent is doing,
not only a queue's, on its row in place of "Working", and under that what it's for
when Cortland knows. The tab's tooltip has the same two lines (the active pane's),
and in a split tab so does each pane's header; tab titles don't change.

| Line | Whose |
|---|---|
| `Fixing sswvc · <title>` | a fix's agent (the stack, or the loose item) |
| `Working on qczcd · <title>` | a queue worker |
| `Reviewing qczcd · <title>` | its reviewer |
| `Leads qczcd · <title>` | the lead of an unfinished item; of several, the one furthest along, a worker at it first: `Leads qczcd and 2 more · <title>` |
| `Leads qczcd · its worker is running tests · 6m` | a lead whose own turn is over, while its worker is at it |

An agent that doesn't say (Codex, for now) shows its state, as before. The first
line goes when the turn ends, the agent needs you or its pane closes. cortlandd tells
the windows (`agent_work`, docs/cortlandd.md).

## Past runs and retention

A finished run stays in `.cortland/queue/` (item files with state `done` or
`dropped`, reports, evidence) and shows under Past runs. `[queue]
retain_days` (default `14`; `0` keeps them forever) says for how long:

```toml
[queue]
retain_days = 14
```

`cortlandd` prunes when it watches a repository's queue (as it starts or
adopts it, and on folder changes) and as its runner ticks, at most once an
hour per repository. It removes a finished run once every item of it
finished (`finished:`, when it was accepted or dropped) more than
`retain_days` days ago:

- a loose item done or dropped: its file, and everything under `reports/`
  named for it (`<id>.md`, `<id>.checks.json`, `<id>.reviews.json`,
  `<id>.answers.json`, a draft's files, and its evidence folder `<id>/`);
- a stack only whole: once every one of its items (phases and fixes) is
  done or dropped and past `retain_days`, each item as above and the stack's
  file. A stack with one open item, or one item too recent, stays whole;
- a run that an item which stays still names (`after`, `fix_of`, `fixes`,
  `followups`) stays too, so nothing kept points at a gone item.

An item without `finished:` is never removed. Pruning never touches git:
branches (merged or not), worktrees and task files stay. Each pruning is
logged by `cortlandd` with the ids it removed.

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
     outside them can't pass checks. (Two items on the same files: decided,
     they're warned about and still run; see Overlapping work.)
   - A failing test as done-when: `done_when: test <name>` must fail on the
     base and pass after the report, with the test file unchanged by the
     worker. Plus a "test first" stack template (write the failing test,
     you accept it, then make it pass).
   - Tests not weakened: done in part (The reviewer, "Weakened tests").
     Deleted or skipped tests and fewer assertions keep an agent from
     accepting the item unless its spec allows it (`weakened_tests: allow`);
     they come to you. Not done: an existing test changed without losing
     assertions, and protected paths.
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

Cortland reads `$HOME/.config/cortland/config.toml` (not `$XDG_CONFIG_HOME`),
so `[queue] enabled = true` there (or the Preferences checkbox) turns the queue
on for the installed app's cortlandd too, once it has this code. For a fully
separate run, give the dev build its own `HOME`, as the end-to-end script does:

```sh
tests/queue_e2e.sh            # ~/Repos/queue-testbed by default
```

It starts the dev build offscreen on `$XDG_RUNTIME_DIR/cortland-qa.sock` with
a scratch `HOME` and config (`[queue] enabled`, fake workers from
`tests/fixtures/fake-queue-worker.sh`), runs every runner path (add, ready,
start, report → checks → review, the automatic round, send back, accept with
worktree cleanup, a two-phase stack, a fix item, retry, drop, a question and
its answer, an early exit, `sandbox: false`, a sandboxed pane's add, and
phase 4: no trust prompt, the person's git identity, the task file, a worker's
fix item, a prompt, a usage limit, an API error, a sandbox denial with allow and
unsandboxed re-run, timeout, budget, stale), prints a
line per step and a summary, then stops the app and its cortlandd and puts the
testbed back on a clean `main`.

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
  after some real use. Workers and reviewers follow `[sandbox] allow_hosts`
  like any other sandboxed pane. A reviewer stopped by a refused host gets no
  reminder and no replacement: the item is yours, with the host in the note.
- **Base branch drift:** review shows "behind main by N". Nothing is ever
  rebased automatically.
- **Stacks:** a fresh worker per phase, with the handoff note.
