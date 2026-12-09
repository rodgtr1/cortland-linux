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

## 4. Blocked flow and limits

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

## 6. Trustworthy checks (to sort out later)

From the Shopify Rust rewrite post; see queue.md phase 6. Decide scope and order before starting.

- [ ] Declared files: `touch:` / `dont_touch:` checked against the diff; no two items with overlapping patterns run at once.
- [ ] Failing test as done-when (fails on base, passes after, test unchanged); "test first" stack template.
- [ ] Tests-not-weakened check (deleted/changed tests, new skips).
- [ ] "Find work" items that produce drafts.
- [ ] Check duration per item and per queue.

## Later / not in this experiment

- [ ] Reviewer on a different model before review (`review_by:`).
- [ ] Yes/no model questions about each diff, asked twice, blocking on yes.
- [ ] Mac parity (same file format and protocol).
- [ ] Combining several unmerged dependencies into one base.
- [ ] Dispatch to cloud agents.
- [ ] Automatic worktree cleanup after merge.
