---
name: delegate
description: Delegate an implementation task to a worker agent in a visible Cortland pane, supervise it, then independently review the result and iterate with feedback until it passes. Runs as a one-worker Cortland task, so the worker gets the user's request verbatim and reports back on its own. Defaults to the supervising CLI's family; say "cheap" for a lighter model, or name a provider or model explicitly (e.g. "delegate sonnet", "delegate codex terra", "delegate neon"). Use when the user says "delegate this", "have opus do this", "send this to a worker", "spin up a worker for this", or wants the calling agent to hand off build work and act as the reviewer. The worker is a separate interactive CLI process driven via cortland-ctl; the caller stays as supervisor.
cortland-palette: true
cortland-palette-label: Delegate to Worker
---

# Delegate

Hand a well-specified task to one worker agent in a split pane, then review its
work yourself (the diff, the tests, its report) and send it feedback until the
work passes or you escalate to the user. You, the supervisor, never do the
implementation; you own the spec and the verdict.

It runs as a Cortland **task** with one worker (see the `cortland-panes`
skill, "Tasks"). Cortland writes the worker's prompt from the user's request
word for word, its part, and "done when"; the worker asks and reports with
`cortland-ctl ask` / `report`, and those arrive in your input. Nothing is
scraped from the screen.

## Preconditions

Check these in order. Each failure means something different, so report the
one that failed and stop (don't run the workflow degraded):

```sh
test "$CORTLAND_ENV" = 1   # not set: this terminal is not a Cortland pane
command -v cortland-ctl    # missing: Cortland's CLI is not installed or not on PATH
cortland-ctl ping          # fails: a Cortland pane, but the control socket is
                           # unreachable (typical inside a codex sandbox; retry
                           # with escalated permissions before giving up)
cortland-ctl task 2>&1 | grep -q 'new | spawn'   # fails: this Cortland predates tasks; ask the user to update it
```

Check room: `cortland-ctl pane list`. A tab holds at most 4 panes; if yours is
full, ask before closing anything.

## 1. Pick the worker

Argument form: `[provider] [model] <task>`.

**No model given:** default by who is supervising. You know which CLI you are.
The model ids below are examples and may change as providers update them.

| Supervisor | Default worker |
|---|---|
| claude | `claude --model opus` |
| claude, when the user said "cheap" | `claude --model sonnet` |
| codex | `codex -m terra` |
| pi | Claude model: `claude --model opus`; OpenAI model: `codex -m terra` |
| agy (Antigravity / Gemini) | `agy --model gemini-4-neon-medium -i` |

Same-tier supervision (for example, Opus supervising Opus) is normal: the value
is a clean context for the build, an independent review, and the user's main
conversation staying free, not a bigger model on top. A smaller model like
Sonnet suits work that is mechanical and fully specified; suggest it when
that's the case, but use it only when the user agrees.

**Named explicitly** (examples; pass whatever model id the user names through
verbatim):

- `delegate sonnet <task>` / `delegate claude sonnet <task>`: `claude --model sonnet`
- `delegate opus <task>`: `claude --model opus`
- `delegate codex terra <task>`: `codex -m terra`; `delegate codex sol <task>`: `codex -m sol`
- `delegate neon <task>` / `delegate gemini <task>` / `delegate agy <task>`: `agy --model gemini-4-neon-medium -i` (`agy models` lists available ids and levels; pass one only when the user names it).

A bare model infers the provider: e.g. `opus`, `sonnet`, `haiku` are `claude`;
`sol`, `terra` are `codex`; `neon`, `gemini` are `agy`. Pass the model through
exactly as given; do not expand ids yourself (a wrong id is the most common
launch failure). If the CLI rejects it (the pane exits at once with a model
error), report that and offer the provider's default.

**Check the chosen CLI is installed before spawning:**

```sh
command -v claude   # or codex, agy, pi — whichever CLI you picked
```

If the chosen CLI is missing from `PATH`, do not spawn a pane that dies on
startup. Tell the user it isn't installed, check which of `claude`, `codex`,
`agy`, and `pi` are available (`for c in claude codex agy pi; do command -v "$c"; done`),
and offer an installed one instead.

The model flag is `--model` for `claude` and `agy` but `-m` for `codex`. `agy`
needs `-i` last: Cortland appends the brief as the final argument, and `-i`
makes it the opening prompt of an interactive session. Don't add permission
flags: workers started as `claude`, `codex` or `agy` get Cortland's.

**Second opinion (optional).** If the user asks for one ("delegate with
review"), add a reviewer from a different installed family once the builder has
reported, so it reviews finished work (check `command -v` first):

```sh
cortland-ctl task spawn <task> --role reviewer --part "review the impl worker's diff; don't edit" \
  --done-when "each problem listed with file:line, or none found" -- agy --model gemini-4-neon-medium -i
```

## 2. Start the task

Start it with the user's request **word for word**, not your summary. This
pane becomes the lead:

```sh
cortland-ctl task new "<the user's request, verbatim>" --title "<3-5 words>"
# {"task":"tk3f9","file":"/repo/.cortland/tasks/tk3f9.md"}
```

Then record the spec as notes. They go into the task file, which the worker is
told to read first. A good spec is concrete:

```sh
cortland-ctl task note tk3f9 "Files: src/auth.ts, src/session.ts. Don't touch the public API of login()."
cortland-ctl task note tk3f9 "Checks: bun test && bun run typecheck. No commits."
```

## 3. Spawn the worker

```sh
cortland-ctl task spawn tk3f9 --role impl \
  --part "<what to build, in a few sentences; name the files. Implement it directly: don't delegate, split panes, or start other agents.>" \
  --done-when "<checkable criteria: the exact commands that must pass, and what must hold>" \
  -- claude --model opus
# {"worker":"tk3f9.1","name":"impl","pane_id":"…"}
```

- **No prompt in the command.** Cortland writes it. `--part` holds up to 8000
  characters and `--done-when` 4000; longer detail goes in `task note`.
- The worker id (`tk3f9.1`) works anywhere a pane does.
- Default to the same checkout, since you are reviewing, not editing. If you
  or another agent are editing the same files, add `--worktree <branch>`.

## 4. Wait, and answer questions

Don't end your turn after spawning. Block until the worker has something:

```sh
cortland-ctl wait children --timeout 900000
```

It returns events as they happen. Each one also arrives in your input as
`<cortland from="tk3f9.1 impl" task="tk3f9" kind="…">`.

- **`question`**: answer it with `cortland-ctl send tk3f9.1 "<answer>"`, then
  wait again. If it's a real decision the user should make, ask the user.
- **`report`**: go to step 5.
- **`agent_state` "ready"**: the worker stopped at a prompt for a person (an
  approval or a question). `cortland-ctl pane read tk3f9.1 --source visible
  --lines 40`. A routine approval within the task's scope you may answer with
  `pane send-key`; anything else, ask the user.
- **`agent_state` "done" with no report**: its turn ended without reporting.
  Read the pane, then `send` it: "Report against done-when with cortland-ctl
  report."
- **`exit`**: the worker's program ended. Read the last lines in the event and
  report what happened.
- **Timeout (exit 1)**: check `pane read tk3f9.1 --source visible --lines 20`;
  if it's still working, wait again.

**agy supervisors:** agy moves long commands into background tasks and ends the
turn, which skips the review. Wait in short slices (`--timeout 60000`) and
repeat; never write "waiting for the worker" and end your turn.

## 5. Review independently, then iterate

The report is a claim, not evidence. Read the task file again first, so you
review against what the user asked, then:

- `git status` and `git diff` (in the worker's worktree if it has one): read
  the actual changes.
- Run the done-when commands yourself.
- Check for scope creep: files or behavior the part didn't call for.

**If it fails**, send one consolidated round of feedback, not a drip:

```sh
cortland-ctl send tk3f9.1 "Review feedback: <specific defects, file:line>. Fix these, rerun <checks>, and report again."
```

Then wait again (step 4). **Two feedback rounds at most.** If it still fails,
stop and tell the user honestly what's wrong rather than looping.

**If it passes:** `cortland-ctl task accept tk3f9.1`.

## 6. Finish and report

```sh
cortland-ctl task done tk3f9 --summary "<the user's request, point by point: done and where, or not and why>"
```

`done` closes the worker's pane (a worktree stays on disk) and writes the
summary into the task file. If the user wants to keep watching or talking to
the worker, skip `done` and leave it open; say so.

Report to the user: what you delegated and to which model, your own verdict on
the diff and checks (not the worker's), what the feedback rounds changed,
anything you'd still fix, and the task file's path.
