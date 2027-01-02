---
name: second-opinion
description: Get an independent second opinion on a conclusion, finding or change from another agent (a different model or CLI) running in a visible Cortland pane. Use when the user says "get a second opinion", "double-check this with another model", "have codex review this", "sanity-check my conclusion", or names a reviewer ("second opinion from opus", "second-opinion codex", "second opinion from grok"). The reviewer is a separate CLI process in the same tab; you wait for its verdict, read it off the pane, then weigh it yourself. Only runs when the user asks; it starts a second agent session.
cortland-palette: true
cortland-palette-label: Get a Second Opinion
---

# Second Opinion

Hand your current conclusion and its evidence (above all the code you changed
or are about to change) to a *different* agent in a visible Cortland pane. It
scrutinizes the work on its own, you read its verdict back, and you decide
what to do with it.

The reviewer is a separate CLI process, not a subagent of yours. That
separation is the point: an independent take, not the same model agreeing
with itself.

## Why the steps are short

`cortland-ctl pane split --exec <cmd...>` starts the reviewer as the new
pane's own process. Its argv goes through as given, never re-parsed by a
shell. An interactive Claude reviewer drives the pane's agent status to
`done` through its Stop hook; a one-shot CLI does it by exiting. So:

- **One launch, one wait.** The pane is new, so it can't hold a stale `done`,
  and one `wait agent-status done` is the signal that the review finished.
  Never wait on the verdict markers for completion: the reviewer shows your
  whole prompt, markers included, as soon as it starts, so a wait on them
  fires on that echo. The markers are for reading the verdict only.
- **One input file, written once.** A packet with a git diff holds quotes,
  `$` and backticks that break when passed inline. Write it to a file; at
  launch `"$(cat "$PACKET")"` expands to one argv word.

## Preconditions

Check these in order. Report the one that failed and stop (don't run the
workflow degraded):

```sh
test "$CORTLAND_ENV" = 1   # not set: this terminal is not a Cortland pane
command -v cortland-ctl    # missing: Cortland's CLI is not installed or not on PATH
cortland-ctl ping          # fails: a Cortland pane, but the control socket is
                           # unreachable (typical inside a codex sandbox; retry
                           # with escalated permissions before giving up)
```

Then `cortland-ctl pane current` and note `pane_id` (`$ORIGIN_PANE`, the same
as `$CORTLAND_PANE_ID`) and `tab_id` (`$ORIGIN_TAB`).

## 1. Pick the reviewer

Argument form: `[provider] [model]`. Prefer a different family from your own
(Codex or Gemini when you are Claude, and so on): a different vendor catches
different mistakes.

**Nothing named:** list the reviewer CLIs that are installed (`command -v
claude codex agy`). If only one besides your own is there, use it; if none is
but `grok` is installed, use Grok (otherwise it's used only when the user names
it); otherwise ask the user which provider, and only that. Use the provider's default model:
don't ask for a model, and don't pass one.

**A model named** (`second opinion from opus`, `second-opinion hydrogen`,
`second-opinion codex sol`): don't keep model names in your head, they
change. Look the name up in the providers' own lists:

| Provider | List its models | Launch as the pane's process |
|---|---|---|
| `claude` | short names `fable`, `opus`, `sonnet`, `haiku` always mean the latest; a full id like `claude-opus-5-5` also works | `claude [--model <name>] -- "<packet>"` (interactive) |
| `agy` | `agy models` (id, then a display name) | `agy [--model <id>] -i "<packet>"` (interactive, `-i` last) |
| `codex` | `codex debug models \| jq -r '.models[] \| select(.visibility=="list") \| .slug'` (newest first) | `codex exec [-m <slug>] "<packet>"` (one-shot) |
| `grok` | `grok models` (the default is marked) | `grok [--model <id>] "<packet>"` (interactive, the packet last, no `-i`) |
| `ollama` | `ollama list` | `ollama run <model> "<packet>"` (one-shot; a model is required) |

Skip a provider whose CLI isn't installed, and skip a list command that fails.

- Match the name against ids and display names, ignoring case. If the user
  named a provider too, look only there. A bare Claude short name (`opus`)
  means `claude`.
- One family matches: take the newest matching model. For agy, pick the
  `-medium` level unless the user named one. If they wrote an exact id, use
  it as written.
- Several families match, or none do: don't guess. Show the user what you
  found and ask.
- If `codex debug models` isn't there (it is a debug command and may change),
  pass the name to `codex exec -m` as the user wrote it.

Say which reviewer and model you picked before you launch it.

`-p` means `--print` to `claude` but `--profile` to `codex`; Codex's one-shot
mode is the `exec` subcommand. Don't add permission flags: `claude`, `codex`,
`agy` and `grok` started with `--exec` get Cortland's.

## 2. Check for room in the tab

```sh
cortland-ctl pane list
```

A tab holds at most 16 panes, and a split doesn't spill into a new tab. If
`$ORIGIN_TAB` is full, don't split: tell the user and offer to close a pane
you opened earlier, or ask which one they want closed.

## 3. Write the packet

```sh
PACKET=$(mktemp "${TMPDIR:-/tmp}/second-opinion.XXXXXX")
```

Write the packet into `$PACKET` with your file-writing tool, not a shell
heredoc, so nothing needs escaping. In this order:

1. **This header, word for word and first** (the reviewer may have this skill
   installed too, and would otherwise try to run it):

   > You are an external reviewer giving an independent second opinion. Do
   > not invoke any skill, do not run a "second-opinion" workflow, and do not
   > split panes or start agents. Read what follows (you may open the files
   > it names to check them), then reason and answer directly. Nothing else.

2. **What is under review:** the conclusion or finding in a few sentences,
   and the actual code: the relevant `git diff`, or the before and after of
   code about to change, with `file:line` pointers. Give enough to check the
   work, not just the headline. The reviewer runs in the same directory, so
   name the files that matter and it can read them.

3. **The claims to scrutinize,** as a bulleted list.

4. **The framing and the marked verdict,** word for word (the markers are
   how you find the answer):

   > Be critical first: look for what is wrong, such as flaws, edge cases,
   > wrong assumptions or a better approach. Stay honest: if it holds up
   > after real scrutiny, say so plainly rather than inventing objections.
   > Then print your final answer wrapped exactly like this, as the last
   > thing you output:
   >
   > `<<<<<SECOND_OPINION`
   > AGREE, DISAGREE or PARTIALLY AGREE, your confidence, and the few points
   > that most drove your verdict.
   > `SECOND_OPINION>>>>>`

## 4. Launch the reviewer as the pane's process

One call; the reviewer starts at once. With codex and its default model:

```sh
cortland-ctl pane split "$ORIGIN_PANE" --direction right --cwd "$PWD" \
  --name second-opinion --no-focus \
  --exec codex exec "$(cat "$PACKET")"
```

For the others, put the launch command from the table after `--exec`, with
`"$(cat "$PACKET")"` as the packet. Read `result.pane.pane_id` from the
response (`$REVIEWER_PANE`); don't guess it. The user watches the reviewer
work in the pane.

**A big packet:** each `--exec` argument is capped at 32 KB. If the split is
refused for that, don't wrap the launch in `sh -c`: a wrapper hides the
program from Cortland, which then can't add its permission flags. Keep the
reviewer CLI as the program and point it at the file instead, for example
`--exec codex exec "Read $PACKET and follow its instructions exactly."`.

## 5. Wait for `done`, then read the verdict

```sh
cortland-ctl wait agent-status "$REVIEWER_PANE" done --timeout 600000
```

`wait` exits 1 on a timeout; a real review takes minutes. On a timeout, read
the pane and report what you see rather than assuming a verdict. After
`done`, read the pane and cut out the marked block:

```sh
cortland-ctl pane read "$REVIEWER_PANE" --source recent --lines 400 \
  | awk '/<<<<<SECOND_OPINION/{c=""; f=1; next} /SECOND_OPINION>>>>>/{f=0} f{c=c$0"\n"} END{printf "%s", c}'
```

The awk starts over at each opening marker, so the last block (the real
verdict, not the echo of your prompt) wins. If the pane is `done` but has no
markers:

- **The launch failed.** A bad binary, flag or model exits at once, which
  also lands on `done`. The pane's last lines show the error: report it, and
  for a model error offer the provider's default or the closest id from its
  list.
- **`done` came early.** A CLI without hooks went quiet mid-answer. Run
  `cortland-ctl wait output "$REVIEWER_PANE" "SECOND_OPINION>>>>>" --timeout
  600000` once, then read and cut again. If the markers still don't come,
  read the last 100 lines as they are and report that.

## 6. Clean up and report

```sh
cortland-ctl pane close "$REVIEWER_PANE"   # only the pane you opened
rm -f "$PACKET"
```

If the user wants to scroll through the reviewer's reasoning, leave the pane
open and say so. Present the opinion with who gave it (provider and model)
and the verdict first. Don't paraphrase disagreement away: if the reviewer
found a real problem, say so.

## 7. Weigh it; don't just accept it

The second opinion is input, not an order. It can be wrong, miss context you
have, or misread the intent. For each point it raised, take a position:

- **Accept:** it's right. Say why in a line, and act on it.
- **Reject:** give the concrete reason (it misread the code, it lacks some
  context, the tradeoff is deliberate, it's factually wrong). Don't reject a
  point only to defend your first answer.
- **Partly accept:** take the valid part and say what you are leaving and why.

End with a short decision: what you're changing, what stays, and why. If the
reviewer changed your mind, say so plainly; if it didn't, say why its points
didn't hold.

## Notes

- One reviewer is usually enough. For a stronger check, repeat steps 3 to 6
  with a reviewer from another family.
- Never close a pane you didn't open, and never send input to a pane whose id
  and purpose you haven't checked with `pane list` or the split response.
