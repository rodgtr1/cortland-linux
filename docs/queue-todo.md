# Queue: to-do

Design: [queue.md](queue.md). Branch `queue-experiment`. Check items off as
they land. Each phase ends usable on its own. Review this list before work
starts.

## 0. Before starting

- [x] Review `docs/queue.md` and this list; settle the open questions (see Decisions in queue.md).
- [x] Confirm the dev build runs beside the installed app (`CORTLAND_SOCKET_PATH=…cortland-dev.sock build/cortland`).
- [x] Make a throwaway test repo: `~/Repos/queue-testbed` (`touch FAIL` makes its check fail).
- [x] Add `[queue] enabled` (default false) and `max_running` to config (`src/config.h`); nothing below is reachable without it.

## 1. File and state core (pure, tested)

- [x] `src/queue.h/.cpp`: `Item`, `Stack` structs; ids (`q…`, `s…`) reusing the taskboard alphabet.
- [x] Parse/render item files (front matter + verbatim body); unknown fields kept on rewrite.
- [x] Parse a `stack: true` file into a stack plus one item per `##` section, each `after` the previous.
- [x] State machine as a pure function: `next(state, event) → state | error`, covering every arrow in queue.md.
- [x] Ready rule: no checks configured requires a sentence `done_when`.
- [x] Dependency rule: deps met for `after_mode` accept vs checks.
- [x] Base rule: default branch / single unmerged dep's branch / wait with "merge … first".
- [x] Pick-next: panel order, deps met, base decidable, under `max_running`.
- [x] Stale rule: a dependency retried or dropped marks started dependents stale.
- [x] Fix items: `fix_of` appends to the end of the owner's stack; owner gets `fixes`.
- [x] Atomic save, O_EXCL create (reuse taskboard helpers).
- [x] Unit tests for all of the above in `tests/`.

## 2. Runner and CLI

- [x] Protocol: `queue_add/list/show/ready/accept/send_back/retry/drop/start/stop/status` in `docs/protocol.md`.
- [x] Handlers (in `cortlandd`, `tools/daemon/daemonqueue.cpp`; `automation.cpp` only opens the queue's tab); agent (restricted) panes can only add drafts and can't ready/accept/send back.
- [x] `cortland-ctl queue …` subcommands, including `--file` for stacks and `--fix-of`.
- [x] Runner per repo (in `cortlandd`, beside its tasks; see queue.md "The runner"): start/stop, `max_running`, off by default.
- [x] Cortland-as-lead: `leadPane = queue:<repo>`; route report/question/exit/agent_state to the runner.
- [x] Spawn: create the worktree on the decided base, open it in the `Queue · <repo>` tab, start the worker with a brief that includes the handoff notes for its dependencies.
- [x] On report: `checking`, run verify in the worktree, then `review`, or send the failure back once.
- [x] Send back: feedback to the same worker pane, state back to running.
- [x] Accept / retry / drop, with the pane closing rules; `--remove-worktree`.
- [x] On accept, remove the worktree folder if it's clean (branch kept); a dirty one is left and noted in the item.
- [x] Workers sandboxed by default; `sandbox: false` per item.
- [x] Review shows "behind main by N".
- [x] Record `branch`, `base`, `worktree`, timestamps, check results in the item file.
- [x] End-to-end script: `tests/queue_e2e.sh` (dev build, own socket, `~/Repos/queue-testbed`, fake workers in `tests/fixtures/fake-queue-worker.sh`).
- [ ] Dogfood: queue a real small Cortland fix and a 2-phase stack from the terminal.

## 3. Panel

Build to the approved tracks mock: https://claude.ai/artifact/33Mqj3RX37fQ9bdjgnDym1

- [x] Needs you strip, tracks with stations and fix spurs, detail drawer, motion as in the mock.
- [x] The panel next to Agents, for the focused pane's repo (`QueueView.qml`; sidebar at narrow width, a pane at full width). Laid out as the mock's tracks rather than sections by state: Needs you (review, then blocked, then stale) leads.
- [x] Stacks as tracks with progress; base in the drawer, fixes as spurs under their station.
- [x] Per-state actions (Edit spec, Mark ready, Go to pane, Open diff against base, Check output, Accept, Send back, Add fix, Retry, Drop).
- [x] Drag to reorder → `order:` field (`queue_order`, `cortland-ctl queue order`).
- [x] "+ Add" and palette "Queue: Add item" open a spec template in the editor (`queue_template`, `cortland-ctl queue new`).
- [x] Folder watcher: dropped `.md` files get an id, a rename and draft state; edits refresh the panel (pushed `queue` state events, no polling).
- [x] "No checks in this repo" warning.
- [x] Specs read badly: the drawer shows raw markdown (`**`, `##`, backticks). Render the spec there: headings, lists, code, bold, links.
- [ ] Writing and editing specs: edit in Cortland's editor with a rendered preview beside it, instead of plain text. A stack file's phases show as separate sections.
- [x] Review against the spec: an item in review shows its "Done when" beside the worker's report and the check results, so the result is judged against what was asked.
- [x] Bug: in the narrow layout (left panel), the drawer's X (`QueueDrawer.qml`, close `TapHandler`) sits over the narrow header's + Add (`QueueView.qml`, `narrowHead`). TapHandlers don't stop a tap, so closing the drawer also runs `addItem()`: a blank spec opens in the editor and an empty `new-item-N.md` is left in `.cortland/queue/`. Fix: an input-blocking background (`MouseArea` filling the drawer, under its content) so no tap on the drawer reaches the panel below; test that tapping X in the narrow layout doesn't add an item. Then clear the empty `new-item-*.md` files it left.
- [x] Friction: the `Queue · <repo>` tab opens with a blank shell (the anchor, `daemonqueue.cpp`) on the left and the worker split to its right, so it looks like a stray pane and takes half the tab. Options: start the first worker in the anchor's place; hide the anchor while workers run; or no anchor at all (the tab is made from the first worker, closes or shows an idle placeholder when the last one ends).
- [x] Friction: a blocked item's question is cut off in the panel (it shows `reason`, truncated mid-sentence), so a long question, often several numbered points, can't be read or answered without opening `.cortland/tasks/<task>.md`. Show the whole question in the drawer, rendered, scrollable.
- [x] Review alert is a decision, not the details: clicking a "Needs you" review card opens the full drawer (spec and all, raw) and scrolls to the feedback box at the bottom (`QueueView.qml`, needs-you card → `select` + `focusFeedback`). It should open a compact review box instead: the item's title, checks result, a one-line verdict or report summary, and Accept / Send back (feedback box) / View diff. The full details (spec, report, check output) stay where they are, on clicking the track.
- [ ] A stack diagram in the full-width view ("Queue: Open Full Width", `QueuePane.qml`; there's no way in from the panel yet, add one): a modern diagram of the stack, phases as connected nodes with branch/base, each with its state, worker, checks, time and cost, and its fix items as spurs; click a node for the decision drawer. The side panel stays the compact tracks.
- [x] Bug: after Accept, the panel shows "Invalid arguments for command: queue_list (cwd: an absolute directory in the repository)". Accept removed the clean worktree, the accepted worker's pane is still focused, and the panel asks for the queue of the focused pane's (now deleted) directory (`daemonqueue.cpp`, cwd check). Fix: for a queue worker's pane use the queue's root (its task's `queue:<root>` lead); otherwise fall back to the last root shown; never show the raw daemon error.
- [x] Bug: the accepted worker's pane stays open ("accepted"), though queue.md says it closes on accept. Close it, or if it's kept on purpose (to read the transcript), say so and don't let it point at the removed worktree.
- [x] Bug (since "no anchor shell; the first worker opens the tab"): Accept & start next on a stack leaves a dead Queue tab and opens a new one. Accept closes the accepted worker's pane and removes its worktree, but its "Queue · <repo>" tab stays, with the changes view still bound to the removed folder: "Couldn't load the changes in this turn: git for-each-ref failed: fatal: cannot change to '…/queue-qn9bu-…': No such file or directory", and the sidebar says "This pane's folder is gone". The next phase's worker then opens a second Queue tab, since the old one no longer has a queue pane to be found by. Seen accepting s85q9 phase 1. Fix: Accept closes the accepted worker's pane and, when nothing else is left in it, its tab. Keep opening each next phase in a new tab: that's wanted (each step gets its own tab). A view bound to a removed worktree drops that binding instead of showing a git error.
- [x] Found fixing Accept: `queue_status` still reports a closed anchor shell as `anchor_pane` (it's in no tab), so `queueEnsureAnchor` may treat it as live (ties into the anchor friction item above). And `task close` / `task done` hit the same "cannot close the last pane" refusal for any worker alone in its tab.
- [x] Accept and start the next phase: on a stack, Accept leaves the next phase a draft, so nothing starts until you mark it ready. Offer "Accept & start next" (marks the next phase ready), or mark the stack ready from its track (below).
- [x] Fix ticks on a compact track: a fix is drawn right after the station it fixes (`QueueView.qml`, "A fix: a small dashed tick"), which reads as if it runs next, though it runs where it sits in the stack (a fix added later runs after the last phase). Draw it as a spur below its station, or say its place in a tooltip. The fix tick also has no tooltip (stations show "label · status"); give it one ("Fix for Phase 1 · draft").
- [x] Bug: clicking a dot on a compact track always opens the current phase, so earlier or later phases can't be opened from it. The dot's TapHandler selects it, then the track row's TapHandler (`QueueView.qml`, "A stack line opens its first station needing you") fires too and selects the current one. Same cause as the drawer X adding an item: TapHandlers don't stop a tap. Fix the class: controls on a row (dots, fix ticks, buttons) take the tap (exclusive grab, or the row's handler ignores taps on them); test that tapping phase 1's dot opens phase 1 while phase 3 runs.
- [x] A stack track can be expanded to show each phase, but nothing says so: found by accident in the first real run. Add a visible expand affordance (chevron, or "expand" on hover). Either make the collapsed row's dots work (bug above) or make the collapsed row one target that expands.
- [x] The track's count ("2/4") counts phases only, while fix ticks show as dots too, so after adding a fix it reads as wrong. Count fixes ("2/5") or label it ("2 of 4 phases"), with each fix's state in its tooltip.
- [x] Mark ready from the tracks list: keep Start and Mark ready separate (you choose which tracks the runner may take), but put a Mark ready button on each track or draft station in the list, so you can go down the list and switch on the ones you want without opening each drawer. A stack's button could mark the whole track ready.

- [x] A queue task should carry its item id (and root) as fields. The proof card (proof cards phase 2, `src/proofcard.cpp` `queueItemOf`) parses the id from the task title "Queue <id>: …"; a title change would silently break Accept on queue items.
- [x] ~~Dropped: proof cards and the queue are separate now.~~ On the proof card branch (`queue/qjnch-phase-2-the-proof-card`), read the new field instead of the title: in `src/automation.cpp`'s Agents row (`if (task)` block, beside `row["taskTitle"]`) add `row["queueItem"] = task->queueItem`; in `ProofCard::load` set `m_queueItem` from `row["queueItem"]`; delete `proofcard::queueItemOf` and its tests. Queue tasks made before the field have none, so their cards won't offer Accept (the panel's Accept still works).

- [x] Past runs: a finished stack or item drops out of the panel (expected), but its record can't be found again from Cortland. Everything is still on disk (item files with state done, reports, task files, check results), so add a "Past runs" view (a section or filter in the panel, fuller in the full-width view): finished stacks newest first, each with its phases, sign-offs or review notes, fix items, branch and PR link; open one read-only. Keep dropped items there too. Prune with a setting (e.g. 90 days) rather than never. (Done: the panel's folded Past runs section, fuller full width, opening the drawer read only; `[queue] retain_days`, default 90, prunes in cortlandd; Open PR keeps the PR on the stack. See queue.md, "Past runs and retention".)

- [x] Plan with an agent (a setup questionnaire): the queue's options (stack, phases, worker, reviewer, base, `after:`, `after_mode`, review mode, done when) are only learned by asking an agent today. In the run the person didn't recognize a finished stack as theirs, the worker/reviewer lines were dropped from an agent's add, and starting from unmerged work (`after:` on a stack) took reading the code. The empty panel says "Plan work with an agent" and opens a planning conversation in an agent pane with the queue skill. Agent-led, not a form: the agent reads the code and proposes. It asks only what's the person's to decide, explaining each in a line:
  - the goal, and what "done" looks like;
  - one change or several steps (it proposes the split and says why);
  - where it starts: main, or on top of unfinished work (`after:`);
  - how hands-off: check each step; an agent reviewer signs off and you review the stack at the end; or run overnight (sets `review`, `after_mode`, reviewer, and marks every phase ready up front, in one choice);
  - which models, with a recommendation and its trade-off (e.g. Opus works, Neon reviews).
  It ends in a preview before anything is added: the stack diagram, each spec rendered, worker and reviewer shown, with Add and Change. (Done in two phases: `queue propose` and the preview in the panel, with the worker and reviewer pickers, review mode, sandbox and the hands-off choice; then the empty panel's "Plan work with an agent" and the questionnaire in the cortland-queue skill. See queue.md, "Plan work with an agent" and "Proposed plans".) The preview is where the person sets the fields agents may not (worker, review_by, review, sandbox) with a click, so the rule holds without editing files. A small request gets a single proposed item and "add it?", not an interview. Terms (stack, track, item, phase) get a one-line explanation where they first appear, and on hover in the panel.

- [x] "Add it to my queue" from any agent conversation in Cortland: the usual way in to "Plan with an agent" (above). Something worth doing comes up while talking to an agent; the person says "add it to my queue", and a short version of the questionnaire runs, short because the discussion already answered most of it: (1) the agent drafts from the conversation (title, spec, done when, one item or steps); (2) it asks only what the discussion didn't settle, usually one to three quick questions (start from main or on top of X? check each step or overnight? Opus works, Neon reviews, OK?), none if nothing is open; (3) the preview, where the person sets worker and reviewer, then Add. Must work the same in Claude, Codex, Antigravity and Pi panes. The skill already ships to all four (agentinstaller.cpp installs cortland-queue with cortland-panes for each integrated agent); an agent without Cortland's integration installed has neither, so Cortland could say so when the person asks for the queue from such a pane, or offer the install. Today it works without the questions or the preview. Missing too: the right queue from any pane (a worktree's or another folder's pane adds to its repository's queue, or asks which one, instead of failing on the pane's folder). (Done: the skill's short path, "Add it to my queue", drafts from the conversation, asks one to three plain-text questions or none, and ends in `queue propose`; a worktree's pane uses its main checkout's queue; outside a repository the error names the folder and the agent asks the person, then uses `--repo`; a sandboxed pane stays pinned to its own repository, whose worktree link the main checkout must confirm; the empty queue panel names detected agents without the integration, with Install. See queue.md, "Which queue" and "Add it to my queue".)

## 4. Blocked flow and limits

- [x] agy's "this folder is safe" prompt on every queue worktree: agy trusts folders by exact path (`trustedWorkspaces` in ~/.gemini/antigravity-cli/settings.json; a trusted parent like the home folder doesn't count), and each queue item gets a new worktree, so a Neon reviewer or agy worker stops at the prompt every time; it would stop an overnight run. The list here already holds many old Cortland worktrees. Fix: before launching agy in a worktree Cortland made (queue worker or reviewer, `task spawn --worktree`), Cortland adds that path, but only when the main checkout is already trusted there (same repository, so no new trust; an untrusted repo still prompts). Remove the entry when the worktree goes (Accept, Drop). Cortland writes it itself, outside the sandbox, never the agent. Not by answering the prompt with keys (breaks when its wording changes). Check the same for Codex (projects trust in its config.toml) and Claude (~/.claude.json); Claude workers haven't prompted, so it may already be handled there.
- [x] Security (predates the queue): `pane split` / `task spawn --worktree` beside a sandboxed pane, by a person or an unsandboxed agent, runs `git worktree add` (and its hooks) outside the sandbox in that pane's current folder, which the sandboxed agent controls (it can cd into a subfolder with a planted `.git`, hooks or config). Both ensure paths: `tools/daemon/daemontasks.cpp` headless (repoDir = sourceDir) and `src/automation.cpp` splitRequest. The queue's own spawns are pinned to the queue root (`worktree_repo`). Fix: when the source pane is sandboxed, use its sandbox root (only when its git config is protected, as `daemonchecks.cpp` does) or refuse.
- [x] Worker questions → `blocked`, shown inline in the panel and in the agent inbox, plus a desktop notification; answer field sends it.
- [x] Stuck at an approval prompt → `blocked` with "waiting on a prompt in pane N".
- [x] `queue add --fix-of` from worker panes (draft only), in the worker brief.
- [x] Stale detection wired to retry/drop of dependencies.
- [x] `timeout`: stop the worker, then review with the reason.
- [x] `budget_usd`: price from the telemetry rate card, stop on crossing, then review with the reason.
- [x] Sandbox denials → `blocked` with "sandbox denied: <what>"; allow for this item or re-run unsandboxed. Never silent.
- [x] Rate-limit detection pauses the runner, with the reason in the panel header; you resume.
- [x] `cortland-queue` skill: writing specs and stacks for planners; ask vs. fix item for workers.

From dogfooding (2026-12-09): the runner control, prompts, and trust.

- [x] Replace the "Paused" / "Runner on" pill with a real button: "Start runner" when off, "Pause runner" when on, count beside it.
- [x] When the runner is off and items are ready: a line under the header, "Runner paused · N ready items won't start · Start".
- [x] Ready items say "Waiting for the runner" (track status and drawer) while it's paused, with a Start button in the drawer, so the narrow sidebar, where the drawer covers the header, still shows it.
- [x] Blocked on a prompt (not a question): the drawer says so, shows the prompt's text from the pane, and offers Go to pane instead of the answer box, which can't pick a menu option.
- [x] **Priority: no human gate at a worker's start.** Claude's folder-trust prompt stops every sandboxed queue worker: the sandbox gets a throwaway copy of ~/.claude.json (sandbox.cpp, claudeStateCopy), so "Yes, I trust" is lost and each new worktree asks again. Fix: before launching a queue worker, mark its worktree path trusted in that sandbox copy only (projects[<path>].hasTrustDialogAccepted), never in the real file. Then sweep for any other start-up gate (auth, first-run notices, permission mode) with a real worker, so a stack runs end to end with nobody there.
- [x] Git identity in the sandbox: workers can't see ~/.gitconfig, so commits fail with "Author identity unknown". Pass the host's user.name/user.email into the worker (GIT_AUTHOR_*/GIT_COMMITTER_* or a read-only gitconfig) so commits are the user's.
- [x] Worker brief: if a commit fails on identity, ask the lead; never invent an identity (a dogfood worker committed as "Claude" with the user's email).
- [x] The task file must be readable from the sandboxed worker (it lives in the main checkout): mount it read-only or copy it beside the worktree, as dependency reports are.
- [x] Checks in a sandboxed worker survive another worktree's removal: accepting a phase removes its worktree while the next phase runs, and the checks re-used the next worker's launch-time bwrap arguments, which protected the removed worktree's `.git/worktrees/<name>/` pointers, so bwrap refused to start (found in the real-worker run).

## 5. Unattended

Lowest priority: first use is daytime queueing. May wait until that has proved itself.

- [ ] Move the runner into `cortlandd`; the window becomes a view.
- [ ] `[queue] window = "23:00-06:00"` starts/stops the runner.
- [ ] Unattended prompt policy: block and move on.
- [ ] "Last night" summary at the top of the panel.

Considerations for overnight (not decided; they get complicated). The flow is: plan with the agent in the evening, choose overnight (`review: accept`, the reviewer sending back and adding ready fix items itself), and sign off on the whole stack in the morning.
- Limits for the whole stack, not only per item: a reviewer adding fix items, and those reviewed with fix items of their own, can keep going. A cost or time limit for the stack, and no fix items of fix items (or a depth limit). On hitting it: stop and say why.
- One stuck item shouldn't end the night: past `max_review_rounds` or at "needs you" its stack stops (later phases build on it), but other stacks keep running, and the morning view says exactly where it stopped and what it waits for.
- The morning view is a report, not a pile of cards: "3 phases done, 2 accepted first time, 1 sent back once (why), 2 fix items added (what), 1 needs you, cost $X", then one sign-off on the stack, then the PR. Merges the "Last night" summary with the Stack ready card.

## 5b. Agent review and answers (priority)

From the first real run (proof cards, 2026-12-10): the queue saved the work but not the attention. It stopped for the worker's design questions and for the review, and an agent could have handled most of both. Delegating usually means another agent reviews; the queue should too. Without it the queue is worse than `/delegate`, where an agent already reviews each step: this is what makes it worth using. In the run, every per-phase review was an agent's call the person only relayed (phase 1 sent back; phases 2 and 3 accepted with a follow-up each).

- [x] Reviewer agent: when checks pass, a reviewer (`review_by:` per item or stack, `[queue] reviewer` default; a different model from the worker) reads the diff against the spec, not the worker's report, and gives one verdict:
  - **accept**: with a short sign-off (what it checked, why it passes).
  - **accept with follow-ups**: it passes, and the reviewer adds what's left as fix items itself (`--fix-of`), named in the sign-off. The most common verdict in the run. Whether those fix items start as drafts or ready is a setting.
  - **send back**: it writes the feedback.
  - **needs you**: only for scope changes, product choices, or what it can't judge; and for interface changes it can't see (no proof screenshots).
- [x] Bug: an item under agent review already asks for you. As soon as checks pass, the item is in `review` with `agent_review: reviewing`, and the panel puts it under Needs you and opens the review box with Accept / Send back from the state alone; only the "Agent reviewing…" text says it isn't time yet. Seen on the Neon-reviewed fix stack (s85q9). Two problems: it asks for you before it needs you, and acting early races the reviewer (Accept, then the verdict lands on an accepted item; or its send-back and fix items apply to work you already approved). Fix: while the agent reviews, keep it off Needs you; its track shows "Agent reviewing…" with no decision buttons; it moves to Needs you with the sign-off once there's a verdict. Keep an escape ("Decide without the reviewer", behind a menu) that stops the reviewer first, so nothing races. With `review: suggest` the buttons still belong there after the verdict: you keep the last word.
- [x] The default reviewer is the wrong way round: `defaultReviewer` (src/queue.cpp) gives an Opus worker a Sonnet reviewer and a Sonnet worker Opus. A weaker model's sign-off means little: it can't catch what it couldn't have written. Rule: the reviewer is at least as capable as the worker, and from another family when one is installed (Opus → Neon via agy, or Codex's top model; neither installed → Opus; Sonnet → Opus or Neon). Never a smaller model of the same family. A smaller model may run extra mechanical checks (did the claimed tests run), but never gives the verdict. Show the reviewer's model on the sign-off. Evidence: Neon's review of the proof-cards branch found a trust-gate hole that the Opus worker and the Opus lead both missed.
- [x] Keep the worker's evidence with the item: workers cite screenshots in their reports, but put them in their sandbox scratch folder, which is gone by review (phases 2, 3 and 4 of the run; nobody saw the UI). Give each item an evidence folder (`.cortland/queue/reports/<id>/`, readable from the sandbox like the report), tell workers in the brief to save evidence there, and show it in the drawer. The reviewer agent needs it too, for interface changes.
- [x] The sign-off is kept on the item and in the task file, e.g. "Accepted. Proof commands use the checks' runner and sandbox; tests cover pass, fail, timeout and cap. Added qcpu6: proof commands collide with the checks in one checkout."
- [x] The person reviews the stack, not each phase: once a stack's last item is accepted, one "Stack ready" card lists each phase's sign-off, the fix items added and their state, and the stack's branch for one PR. That's the review that matters: what lands on main.
- [x] How far it goes on its own, a setting (`review: suggest | send_back | accept`):
  - `suggest` (default): drafts the verdict and fills the Send back box; you click.
  - `send_back`: sends feedback itself, up to `max_review_rounds` (default 2), then hands it to you.
  - `accept`: also accepts. Accept doesn't merge (it lets the next phase start), so a stack can run overnight; merging to main stays the person's.
- [x] The planning agent as the stack's lead: the agent that wrote the specs (the pane that ran `queue add`) knows what was decided and why, which a fresh agent doesn't (phase 2 asked to merge from the card; the right answer needed "the queue never merges, a stacked branch holds earlier phases"). A stack can name its lead (`lead:` in front matter, default the adding pane while it's open); worker questions go to it first. It answers what the plan settles and escalates by kind: scope changes and product choices go to the person. Without a live lead, questions go to the person as now. Two roles, kept apart: the lead knows the intent and answers questions; the reviewer (above, a different model) checks the diff with fresh eyes.
- [x] Every lead answer is logged in the task file and shown on the item ("answered by lead: …"), so the person reads decisions instead of relaying them, and can overrule one (the override goes to the worker as a correction).
- [x] Record in the task file (verdicts and feedback rounds; lead answers come with the lead): each verdict with its reasons, each feedback round, each answered question, so the person can audit what was decided without them.
- [x] Show the verdict on the review card (and the proof card, once proof cards land): "Checks passed · reviewed by agent: accepted".
- [x] Found adding the lead: right after a cortlandd restart, a lead's `queue answer` / `escalate` is refused (and the lead timeout doesn't run) until some queue action loads that repository (`m_queues`). Load the item's repository on demand, as reviews from before a restart are recovered.

## 6. Trustworthy checks (to sort out later)

From the Shopify Rust rewrite post; see queue.md phase 6. Decide scope and order before starting.

- [x] Planned paths (`paths:`) compared with what other open items plan and change: advice in the panel, the drawer and `queue overlap`; both still run (queue.md, "Overlapping work").
- [x] A fix item compared with the queue and the default branch before an agent adds it: held with what has it until its finder narrows it or says why (queue.md, "Before a fix item is added").
- [ ] Declared files: `touch:` / `dont_touch:` checked against the diff.
- [ ] Failing test as done-when (fails on base, passes after, test unchanged); "test first" stack template.
- [ ] Tests-not-weakened check (deleted/changed tests, new skips).
- [ ] "Find work" items that produce drafts.
- [ ] Check duration per item and per queue.

## Later / not in this experiment

- [ ] Yes/no model questions about each diff, asked twice, blocking on yes.
- [ ] Mac parity (same file format and protocol).
- [ ] Combining several unmerged dependencies into one base.
- [ ] Dispatch to cloud agents.
- [ ] Automatic worktree cleanup after merge.
