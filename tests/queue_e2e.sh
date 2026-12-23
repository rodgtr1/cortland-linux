#!/bin/bash
# End-to-end run of the queue's runner and CLI (docs/queue.md, phases 2 and 3)
# against the dev build, offscreen, on its own socket, with fake workers
# (tests/fixtures/fake-queue-worker.sh) and reviewers
# (tests/fixtures/fake-queue-reviewer.sh) in a throwaway repository.
#
#   tests/queue_e2e.sh [testbed]       (default ~/Repos/queue-testbed)
#
# The testbed is a git repository on `main` whose .cortland/verify.toml runs a
# check that fails while a file named FAIL exists. It must be clean; the run
# puts it back the way it was (queue folder, task files, worktrees and
# queue/* branches removed). The installed Cortland is never touched: the dev
# app gets its own socket, cortlandd, HOME and config, and both are stopped
# at the end. Prints one line per step and a summary; exits 1 on a failure.
set -u
here=$(cd "$(dirname "$0")/.." && pwd)
testbed=$(cd "${1:-$HOME/Repos/queue-testbed}" && pwd) || exit 1
ctl_bin=$here/build/tools/cortland-ctl
fake=$here/tests/fixtures/fake-queue-worker.sh
reviewer=$here/tests/fixtures/fake-queue-reviewer.sh
[ -x "$here/build/cortland" ] && [ -x "$ctl_bin" ] || { echo "build first: bin/build"; exit 1; }
[ -z "$(git -C "$testbed" status --porcelain)" ] || { echo "$testbed isn't clean"; exit 1; }
[ "$(git -C "$testbed" branch --show-current)" = main ] || { echo "$testbed isn't on main"; exit 1; }

sock=${XDG_RUNTIME_DIR:-/tmp}/cortland-qa.sock
scratch=$(mktemp -d "${TMPDIR:-/tmp}/queue-e2e.XXXXXX")
mkdir -p "$scratch/home/.config/cortland" "$scratch/state"
echo ': # scratch home for tests/queue_e2e.sh' >"$scratch/home/.bashrc"
# The person's git identity behind a link out of home (a dotfiles repo), which
# a sandbox can't follow: Cortland must pass it in for commits to be theirs.
mkdir -p "$scratch/dotfiles" "$scratch/home/.config/git" "$scratch/allowed"
printf '[user]\n\tname = Queue Person\n\temail = person@example.test\n' >"$scratch/dotfiles/gitconfig"
ln -s "$scratch/dotfiles/gitconfig" "$scratch/home/.config/git/config"
# Claude Code's state: sandboxed workers get a copy, trusted in their worktree.
echo '{"projects": {}}' >"$scratch/home/.claude.json"
# Cortland reads $HOME/.config/cortland/config.toml.
cat >"$scratch/home/.config/cortland/config.toml" <<EOF
[queue]
enabled = true
max_running = 2
worker = "$fake pass $ctl_bin"
reviewer = "$reviewer accept $ctl_bin"

[sandbox]
# The fake worker and the dev cortland-ctl, inside sandboxed workers.
extra_ro = ["$here/tests/fixtures", "$here/build/tools"]

[sessions]
keep_running_on_quit = false
EOF

# A clean environment: nothing of the pane this runs in (its CORTLAND_* shim,
# approval and socket settings belong to the installed app).
env_dev=(env -i PATH="/usr/local/bin:/usr/bin:/bin" LANG="${LANG:-C.UTF-8}" TERM=xterm-256color
         XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp}" HOME="$scratch/home" XDG_CONFIG_HOME="$scratch/home/.config"
         XDG_STATE_HOME="$scratch/state" CORTLAND_SOCKET_PATH="$sock")
ctl() { (cd "$testbed" && "${env_dev[@]}" "$ctl_bin" "$@"); }

passed=0
failed=0
steps=()
ok() { passed=$((passed + 1)); steps+=("PASS  $1"); echo "PASS  $1"; }
bad() { failed=$((failed + 1)); steps+=("FAIL  $1"); echo "FAIL  $1"; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

field() { ctl queue show "$1" 2>/dev/null | jq -r ".$2 // empty"; }
# Waits until item $1's state is $2 (60 s).
wait_state() {
    local i
    for i in $(seq 1 240); do
        [ "$(field "$1" state)" = "$2" ] && return 0
        sleep 0.25
    done
    echo "  $1 is $(field "$1" state), not $2: $(ctl queue show "$1" | jq -c '{state,reason,checks,checks_detail,waiting}')"
    return 1
}
# Waits until item $1's field $2 is $3 (60 s).
wait_for_field() {
    local i
    for i in $(seq 1 240); do
        [ "$(field "$1" "$2")" = "$3" ] && return 0
        sleep 0.25
    done
    echo "  $1's $2 is $(field "$1" "$2"), not $3: $(ctl queue show "$1" | jq -c '{state,verdict,verdict_text,review_round,agent_review}')"
    return 1
}
add() { ctl queue add "$@" | jq -r '.id'; }
worker_pane() { ctl task status "$(field "$1" task)" | jq -r '.workers[0].pane_id'; }
pane_open() { ctl pane list | jq -e --arg p "$1" '.result.panes[] | select(.pane_id == $p)' >/dev/null; }

cleanup() {
    if [ -n "${app_pid:-}" ]; then
        kill "$app_pid" 2>/dev/null
        for _ in $(seq 1 40); do kill -0 "$app_pid" 2>/dev/null || break; sleep 0.25; done
        kill -9 "$app_pid" 2>/dev/null
    fi
    # The dev app's cortlandd: the one started with this socket.
    for pid in $(pgrep -x cortlandd); do
        if tr '\0' '\n' <"/proc/$pid/cmdline" 2>/dev/null | grep -qx -- "$sock"; then
            kill "$pid" 2>/dev/null
        fi
    done
    sleep 1
    # The testbed as it was.
    git -C "$testbed" worktree list --porcelain | awk '/^worktree /{print $2}' | while read -r wt; do
        [ "$wt" = "$testbed" ] || git -C "$testbed" worktree remove --force "$wt" 2>/dev/null
    done
    git -C "$testbed" worktree prune
    git -C "$testbed" for-each-ref --format='%(refname:short)' refs/heads/queue/ | xargs -r git -C "$testbed" branch -q -D
    git -C "$testbed" reset -q --hard
    git -C "$testbed" clean -q -fdx
    rmdir "$testbed.worktrees" 2>/dev/null
    rm -rf "$scratch"
}
trap cleanup EXIT
trap 'exit 2' INT TERM

# Waits until the shell test $1 holds (10 s).
wait_for() { local i; for i in $(seq 1 40); do eval "$1" && return 0; sleep 0.25; done; return 1; }

# --- the dev app -------------------------------------------------------------------
"${env_dev[@]}" QT_QPA_PLATFORM=offscreen "$here/build/cortland" >"$scratch/app.log" 2>&1 &
app_pid=$!
for _ in $(seq 1 80); do ctl ping >/dev/null 2>&1 && break; sleep 0.25; done
check "dev app answers on its own socket" 'ctl ping >/dev/null 2>&1'
# The app's own first pane, to split test panes from (not a queue tab's).
host=
for _ in $(seq 1 40); do
    host=$(ctl pane list | jq -r '.result.panes[0].pane_id // empty')
    [ -n "$host" ] && break
    sleep 0.25
done

# --- runner off by default; add, ready, start ----------------------------------------
check "runner is off until started" '[ "$(ctl queue status | jq -r .running)" = false ]'
a=$(add "Write a file and commit it." --title "Item A" --ready)
check "add --ready makes a ready item ($a)" '[ "$(field "$a" state)" = ready ]'
d=$(add "Something to do later." --title "Draft item")
check "add without --ready makes a draft" '[ "$(field "$d" state)" = draft ]'
check "ready: draft → ready" 'ctl queue ready "$d" >/dev/null && [ "$(field "$d" state)" = ready ]'
ctl queue drop "$d" >/dev/null
check "drop a ready item" '[ "$(field "$d" state)" = dropped ]'
check "nothing starts while the runner is off" 'sleep 1; [ "$(field "$a" state)" = ready ]'
ctl queue start >/dev/null
check "start: the item runs, reports, checks pass, review" 'wait_state "$a" review && [ "$(field "$a" checks)" = pass ]'
check "the item records branch, base, worktree, task, timestamps" \
    '[ "$(field "$a" base)" = main ] && [[ "$(field "$a" branch)" == queue/$a-item-a ]] && [ -d "$(field "$a" worktree)" ] &&
     [ -n "$(field "$a" task)" ] && [ -n "$(field "$a" started)" ] && [ -n "$(field "$a" reported)" ] && [ -n "$(field "$a" checked)" ]'
check "review shows behind main by N" '[ "$(field "$a" behind_text)" = "behind main by 0" ]'
check "the report is kept with the item" 'ctl queue show "$a" | jq -r .report | grep -q "Round 1"'
report_a=$(ctl queue show "$a" | jq -r .report)
check "no trust prompt: the worktree is trusted in the sandbox's copy of ~/.claude.json only" \
    '[[ "$report_a" == *trusted=true* ]] && [ "$(jq -c .projects "$scratch/home/.claude.json")" = "{}" ]'
check "commits are the person's: git identity passed into the sandbox" \
    '[ "$(git -C "$testbed" log -1 --format="%an <%ae>" "$(field "$a" branch)")" = "Queue Person <person@example.test>" ] &&
     [[ "$report_a" == *"author=Queue Person"* ]]'
check "the task file is readable from the sandbox" '[[ "$report_a" == *taskfile=readable* ]]'
evidence_a=$testbed/.cortland/queue/reports/$a
check "the worker saves evidence from its sandbox in the item's evidence folder, listed by queue show" \
    '[[ "$report_a" == *"evidence=$evidence_a/round-1.png"* ]] && [ -f "$evidence_a/round-1.png" ] &&
     [ "$(ctl queue show "$a" | jq -r ".evidence[0].name + \" \" + .evidence[0].kind")" = "round-1.png image" ]'
pane_a=$(worker_pane "$a")
check "workers are sandboxed by default" '[ "$(ctl pane sandbox-info "$pane_a" | jq -r .sandboxed)" = true ]'
tab_a=$(ctl pane list | jq -r --arg p "$pane_a" '.result.panes[] | select(.pane_id == $p) | .tab_id')
tab_panes() { ctl pane list | jq --arg t "$1" '[.result.panes[] | select(.tab_id == $t)] | length'; }
# Panes in tab $1 that aren't item $2's (its worker, or its reviewer below it).
others_in_tab() {
    ctl pane list | jq --arg t "$1" --argjson w "$(ctl task status "$(field "$2" task)" | jq '[.workers[].pane_id]')" \
        '[.result.panes[] | select(.tab_id == $t) | select(.pane_id as $p | $w | index($p) | not)] | length'
}
check "the first worker opens its queue's own tab, with no other pane" \
    '[ -n "$tab_a" ] && [ "$tab_a" != "$(ctl pane list | jq -r --arg p "$host" ".result.panes[] | select(.pane_id == \$p) | .tab_id")" ] &&
     [ "$(others_in_tab "$tab_a" "$a")" = 0 ] && [ -z "$(ctl queue status | jq -r ".anchor_pane // empty")" ]'

check "checks pass: the reviewer accepts, with a sign-off, and leaves it for you (review: suggest)" \
    'wait_for_field "$a" verdict accept && [ "$(field "$a" state)" = review ] && [[ "$(field "$a" verdict_text)" == *"queue-$a.txt"* ]] &&
     [ "$(ctl queue show "$a" | jq -r ".reviews[0].action")" = for_you ]'
check "the reviewer is a second worker of the item's task, its pane closed after its verdict" \
    'rp=$(ctl task status "$(field "$a" task)" | jq -r ".workers[1] | select(.role == \"reviewer\") | .pane_id") && [ -n "$rp" ] &&
     wait_for "! pane_open $rp"'
check "the reviewer sees the evidence, read-only" \
    '[[ "$(field "$a" verdict_text)" == *"evidence: round-1.png (read-only)"* ]]'
check "the verdict is in the task file" 'grep -q "Verdict, review 1 (review: suggest): accepted" "$(ctl task status "$(field "$a" task)" | jq -r .file)"'
check "a verdict from outside the reviewer's pane is refused" '! ctl queue verdict "$a" accept "Me too." >/dev/null 2>&1'

# --- send back, accept with worktree cleanup ---------------------------------------
ctl queue send-back "$a" "Add one more line, please." >/dev/null
check "send back: review → running" '[ "$(field "$a" state)" = running ] || [ "$(field "$a" state)" = checking ]'
check "send back reaches the same worker, which reports again" \
    'wait_state "$a" review && ctl queue show "$a" | jq -r .report | grep -q "Round 2"'
check "its next report gets a fresh review (round 2)" 'wait_for_field "$a" verdict accept && [ "$(field "$a" review_round)" = 2 ]'
wt_a=$(field "$a" worktree)
ctl queue accept "$a" >/dev/null
check "accept: review → done" '[ "$(field "$a" state)" = done ]'
sleep 3
check "accept removes a clean worktree, keeps the branch" \
    '[ ! -d "$wt_a" ] && git -C "$testbed" rev-parse -q --verify "refs/heads/$(field "$a" branch)" >/dev/null &&
     [[ "$(field "$a" worktree_note)" == removed* ]]'
check "accept closes the worker's pane" '! ctl pane list | jq -e --arg p "$pane_a" ".result.panes[] | select(.pane_id == \$p)" >/dev/null'
check "the queue's tab closes with its last worker" '[ "$(tab_panes "$tab_a")" = 0 ]'

# --- failing checks -------------------------------------------------------------------
f=$(add "Fails once, then fixes it." --title "Fail once" --worker "$fake fail-once $ctl_bin" --ready)
g=$(add "Always fails." --title "Fail always" --worker "$fake fail-always $ctl_bin" --ready)
check "failing checks go back to the worker once, then pass" \
    'wait_state "$f" review && [ "$(field "$f" checks)" = pass ] && [ "$(field "$f" auto_rounds)" = 1 ]'
check "failing twice: review, marked failing" \
    'wait_state "$g" review && [ "$(field "$g" checks)" = fail ] && [ "$(field "$g" reason)" = "checks failed" ] &&
     [[ "$(field "$g" checks_detail)" == *tests* ]]'
wt_g=$(field "$g" worktree)
ctl queue drop "$g" --remove-worktree >/dev/null
sleep 3
check "drop --remove-worktree removes even a failing worktree" '[ "$(field "$g" state)" = dropped ] && [ ! -d "$wt_g" ]'
wt_f=$(field "$f" worktree)
touch "$wt_f/untracked-leftover"
ctl queue accept "$f" >/dev/null
sleep 3
check "accept leaves a dirty worktree in place and says why" \
    '[ -d "$wt_f" ] && [[ "$(field "$f" worktree_note)" == *"uncommitted changes"* ]]'

# --- a two-phase stack ------------------------------------------------------------------
cat >"$scratch/plan.md" <<'EOF'
---
title: Two phases
stack: true
---
## Phase one
Write the first file.
## Phase two
worker: FAKE fixof CTL
Build on phase one.
EOF
sed -i "s|FAKE|$fake|; s|CTL|$ctl_bin|" "$scratch/plan.md"
stack_json=$(ctl queue add --file "$scratch/plan.md" --ready)
s=$(jq -r .stack <<<"$stack_json")
p1=$(jq -r '.items[0]' <<<"$stack_json")
p2=$(jq -r '.items[1]' <<<"$stack_json")
check "a stack plan adds a stack ($s) with one item per phase" \
    '[ "$(field "$p1" stack)" = "$s" ] && [ "$(field "$p2" stack)" = "$s" ] && [ "$(ctl queue show "$p2" | jq -r ".after[0]")" = "$p1" ]'
check "phase one runs; phase two waits for it to be accepted" \
    'wait_state "$p1" review && [ "$(field "$p2" state)" = ready ] && [[ "$(field "$p2" waiting)" == *"accepted"* ]]'
ctl queue accept "$p1" >/dev/null
check "accepting phase one starts phase two on phase one's branch (stacking)" \
    'wait_state "$p2" review && [ "$(field "$p2" base)" = "$(field "$p1" branch)" ]'
check "phase two's brief carries phase one's handoff" \
    'grep -q "### $p1: Phase one" "$(ctl task status "$(field "$p2" task)" | jq -r .file)"'
wfx=$(ctl queue list | jq -r --arg p "$p1" '[.[] | select(.fix_of == $p and .state == "draft")][0].id // empty')
check "a worker's queue add --fix-of makes a draft fix item at the stack's end" \
    '[ -n "$wfx" ] && [ "$(field "$wfx" stack)" = "$s" ] && ctl queue show "$p1" | jq -e --arg f "$wfx" ".fixes | index(\$f)" >/dev/null'

# --- fix item ------------------------------------------------------------------------------
fx=$(add "Fix a bug phase one left." --fix-of "$p1")
check "a fix item joins the end of the stack as a draft" \
    '[ "$(field "$fx" state)" = draft ] && [ "$(field "$fx" stack)" = "$s" ] && [ "$(ctl queue show "$fx" | jq -r ".after[0]")" = "$wfx" ] &&
     [ "$(field "$fx" fix_of)" = "$p1" ] && ctl queue show "$p1" | jq -e --arg f "$fx" ".fixes | index(\$f)" >/dev/null'

# --- retry -----------------------------------------------------------------------------------
old_branch=$(field "$p2" branch)
ctl queue retry "$p2" >/dev/null
check "retry: review → ready, then a fresh run on a new branch" \
    'wait_state "$p2" review && [ "$(field "$p2" branch)" = "$old_branch-2" ] && [ "$(field "$p2" base)" = "$(field "$p1" branch)" ]'
ctl queue drop "$s" >/dev/null
check "drop a stack drops what isn't done" \
    '[ "$(field "$p1" state)" = done ] && [ "$(field "$p2" state)" = dropped ] && [ "$(field "$fx" state)" = dropped ]'

# --- blocked: a question and its answer; an early exit ----------------------------------------
q=$(add "Ask first." --title "Asker" --worker "$fake ask $ctl_bin" --ready)
check "a worker's question blocks the item" 'wait_state "$q" blocked && [[ "$(field "$q" reason)" == *README* ]]'
ctl send "$(worker_pane "$q")" "No, leave the README alone." >/dev/null
check "the answer unblocks it, and it goes on to review" 'wait_state "$q" review'
x=$(add "Exits early." --title "Quitter" --worker "$fake exit $ctl_bin" --ready)
check "a worker that exits goes to review with the reason" \
    'wait_state "$x" review && [[ "$(field "$x" reason)" == *"exited (code 3)"* ]]'
check "send back to an ended worker is refused (retry instead)" '! ctl queue send-back "$x" "more" >/dev/null 2>&1'
ctl queue drop "$q" >/dev/null
ctl queue drop "$x" >/dev/null

# --- the lead: the planning agent's pane answers its worker's question first ------------
ctl pane split "$host" --no-focus --cwd "$testbed" --exec bash "$here/tests/fixtures/fake-queue-lead.sh" \
    "$ctl_bin" "$scratch" "$fake ask $ctl_bin" >/dev/null
wait_for '[ -s "$scratch/lead-item" ]'
lq=$(cat "$scratch/lead-item" 2>/dev/null)
check "an item added from an agent's pane is led by that pane ($lq), as a draft" \
    '[ -n "$lq" ] && [ -n "$(field "$lq" lead)" ] && pane_open "$(field "$lq" lead)" && [ "$(field "$lq" state)" = draft ]'
check "an agent's --worker is left out: the worker is yours to choose" \
    '[ -z "$(field "$lq" worker)" ] && [ "$(field "$lq" sandbox)" != false ]'
# You choose it, in the item's file.
awk -v w="worker: $fake ask $ctl_bin" '/^---$/ && ++n == 2 { print w } { print }' \
    "$testbed/.cortland/queue/$lq.md" >"$scratch/lead-item.md" && cat "$scratch/lead-item.md" >"$testbed/.cortland/queue/$lq.md"
ctl queue ready "$lq" >/dev/null
check "its worker's question goes to the lead's pane, not to you" \
    'for _ in $(seq 1 240); do grep -qF "touch the README too?" "$scratch/lead-got" 2>/dev/null && break; sleep 0.25; done &&
     grep -qF "kind=\"question\"" "$scratch/lead-got" &&
     grep -qF "queue=\"$lq\"" "$scratch/lead-got" && grep -qF "touch the README too?" "$scratch/lead-got"'
check "the lead's answer reaches the worker, and it goes on to review" 'wait_state "$lq" review'
check "the lead's answer is logged on the item and in the task file" \
    '[ "$(ctl queue show "$lq" | jq -r ".answers[0].by + \" \" + .answers[0].kind")" = "lead answer" ] &&
     grep -q "the plan keeps docs for a later phase" "$(ctl task status "$(field "$lq" task)" | jq -r .file)"'
check "answer from another pane is refused" '! ctl queue answer "$lq" "From outside." >/dev/null 2>&1'
# Overrule is for a worker still on the answer (the daemon tests cover it): in
# review its report is in, and Send back carries the correction.
check "in review, overrule is refused: send it back with the correction" \
    '! ctl queue overrule "$lq" "Do update the README after all." >/dev/null 2>&1 &&
     ctl queue send-back "$lq" "Do update the README after all." >/dev/null &&
     wait_for "grep -q \"Do update the README after all.\" \"$(ctl task status "$(field "$lq" task)" | jq -r .file)\""'
ctl queue drop "$lq" >/dev/null

# --- phase 4: prompts, limits, sandbox denials, timeout, budget, stale ----------------------
pr=$(add "Stops at a prompt." --title "Prompted" --worker "$fake prompt $ctl_bin" --ready)
check "stuck at a prompt: blocked, waiting on a prompt, with the pane's text" \
    'wait_state "$pr" blocked && [ "$(field "$pr" blocked_kind)" = prompt ] && [[ "$(field "$pr" reason)" == "waiting on a prompt in pane"* ]] &&
     ctl queue show "$pr" | jq -r .screen | grep -q "Allow this command"'
ctl send "$(worker_pane "$pr")" "1" >/dev/null
check "answered in the pane, it goes on to review" 'wait_state "$pr" review'
ctl queue drop "$pr" >/dev/null

li=$(add "Hits a usage limit." --title "Limited" --worker "$fake limit $ctl_bin" --ready)
check "a usage limit blocks the item and pauses the runner, saying why" \
    'wait_state "$li" blocked && [ "$(field "$li" blocked_kind)" = limit ] &&
     [ "$(ctl queue status | jq -r .running)" = false ] && ctl queue status | jq -r .paused_why | grep -q "hit your limit"'
ctl send "$(worker_pane "$li")" "Go on." >/dev/null
check "told to go on, it reaches review; the runner stays paused until you start it" \
    'wait_state "$li" review && [ "$(ctl queue status | jq -r .running)" = false ]'
ctl queue drop "$li" >/dev/null
ctl queue start >/dev/null
check "start clears the pause" '[ -z "$(ctl queue status | jq -r ".paused_why // empty")" ]'

ae=$(add "Hits an API error." --title "Unreachable" --worker "$fake api-error $ctl_bin" --ready)
check "an API error blocks the item at once; the runner stays on" \
    'wait_state "$ae" blocked && [ "$(field "$ae" blocked_kind)" = api_error ] && [[ "$(field "$ae" reason)" == "API error in pane "*": API Error: Can'"'"'t reach the API server" ]] &&
     [ "$(ctl queue status | jq -r .running)" = true ]'
ctl send "$(worker_pane "$ae")" "Go on." >/dev/null
check "answered, it goes on to review" 'wait_state "$ae" review'
ctl queue drop "$ae" >/dev/null

dn=$(add "Needs a folder outside its worktree." --title "Denied" --worker "$fake denied:$scratch/allowed $ctl_bin" --ready)
check "a sandbox denial blocks the item, never silently" \
    'wait_state "$dn" blocked && [ "$(field "$dn" blocked_kind)" = sandbox ] && [[ "$(field "$dn" reason)" == "sandbox denied: "*"Read-only file system"* ]]'
ctl queue allow "$dn" "$scratch/allowed" >/dev/null
check "allow for this item: it runs again with the folder writable" \
    'wait_state "$dn" review && [ -e "$scratch/allowed/written-by-$dn" ] && [ "$(ctl queue show "$dn" | jq -r ".sandbox_allow[0]")" = "$scratch/allowed" ]'
ctl queue drop "$dn" >/dev/null
dn2=$(add "Denied again." --title "Denied two" --worker "$fake denied:/nonexistent-dir $ctl_bin" --ready)
wait_state "$dn2" blocked >/dev/null
ctl queue retry "$dn2" --unsandboxed >/dev/null
check "or re-run it unsandboxed" \
    'wait_state "$dn2" review && [ "$(ctl queue show "$dn2" | jq -r .sandbox)" = false ] &&
     [ "$(ctl pane sandbox-info "$(worker_pane "$dn2")" | jq -r .sandboxed)" = false ]'
ctl queue drop "$dn2" >/dev/null

cat >"$scratch/slow.md" <<SPEC
---
title: Slow
worker: $fake hang $ctl_bin
timeout: 3s
---
Never finishes.
SPEC
sl=$(ctl queue add --file "$scratch/slow.md" --ready | jq -r .id)
check "timeout: the worker is stopped and the item goes to review with the reason" \
    'wait_state "$sl" review && [[ "$(field "$sl" reason)" == "timed out after 3s"* ]]'
ctl queue drop "$sl" >/dev/null

cat >"$scratch/costly.md" <<SPEC
---
title: Costly
worker: $fake hang $ctl_bin
budget_usd: 1
---
Spends too much.
SPEC
co=$(ctl queue add --file "$scratch/costly.md" --ready | jq -r .id)
wait_state "$co" running >/dev/null
for _ in $(seq 1 40); do [ -n "$(field "$co" worker_id)" ] && break; sleep 0.25; done
usage='{"model":"claude-opus-5-5","inputTokens":0,"outputTokens":1000000,"cacheReadTokens":0,"cacheCreation5mTokens":0,"cacheCreation1hTokens":0,"assistantResponses":3,"userPrompts":1,"contextTokens":1000}'
python3 -c 'import json,socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall((json.dumps({"action":"report_telemetry","pane_id":sys.argv[2],"telemetry":sys.argv[3]})+"\n").encode()); r=s.recv(4096); json.loads(r).get("ok") or print("  report_telemetry:", r.decode().strip())' \
    "$sock" "$(worker_pane "$co")" "$usage"
check "budget_usd: crossing it stops the worker, review with the reason" \
    'wait_state "$co" review && [[ "$(field "$co" reason)" == "over budget: \$"*" of \$1.00"* ]]'
ctl queue drop "$co" >/dev/null

cat >"$scratch/chain.md" <<SPEC
---
title: Chain
stack: true
after_mode: checks
---
## Base
Base work.
## On top
worker: $fake hang $ctl_bin
Builds on it before it's accepted.
SPEC
chain=$(ctl queue add --file "$scratch/chain.md" --ready)
c1=$(jq -r '.items[0]' <<<"$chain")
c2=$(jq -r '.items[1]' <<<"$chain")
check "after_mode checks: the next phase starts once the first passes its checks" 'wait_state "$c1" review && wait_state "$c2" running'
ctl queue retry "$c1" >/dev/null
check "retrying a dependency leaves the started dependent stale, and tells its worker to stop" \
    'wait_state "$c2" stale && [[ "$(field "$c2" reason)" == *"$c1 was retried"* ]] &&
     for _ in $(seq 1 40); do grep -q "Stop: $c1" "$(ctl task status "$(field "$c2" task)" | jq -r .file)" && break; sleep 0.25; done &&
     grep -q "Stop: $c1" "$(ctl task status "$(field "$c2" task)" | jq -r .file)"'
ctl queue drop "$(jq -r .stack <<<"$chain")" >/dev/null

# --- the agent review: send_back and accept modes, follow-ups, needs you, you first -----------
spec_with() {  # title, review_by mode, review mode → a spec file's path
    local f="$scratch/review-$1.md"
    printf -- '---\ntitle: %s\nreview_by: %s %s %s\nreview: %s\n---\nWrite a file and commit it.\n' \
        "$1" "$reviewer" "$2" "$ctl_bin" "$3" >"$f"
    echo "$f"
}
rb=$(ctl queue add --file "$(spec_with "Sent back by the reviewer" send-back-once send_back)" --ready | jq -r .id)
check "review: send_back sends the feedback itself; the next review accepts, and that's left for you" \
    'wait_for_field "$rb" review_round 2 && wait_for_field "$rb" verdict accept && [ "$(field "$rb" state)" = review ] &&
     ctl queue show "$rb" | jq -r .report | grep -q "Round 2" &&
     [ "$(ctl queue show "$rb" | jq -r "[.reviews[].action] | join(\",\")")" = "sent_back,for_you" ]'
check "the reviewer's feedback is in the task file, from the reviewer" \
    'grep -q "Write one more line in queue-$rb.txt" "$(ctl task status "$(field "$rb" task)" | jq -r .file)"'
ctl queue drop "$rb" >/dev/null
ra=$(ctl queue add --file "$(spec_with "Accepted with a follow-up" follow-ups accept)" --ready | jq -r .id)
check "review: accept accepts by itself (never merging), with the reviewer's follow-up as a draft fix item" \
    'wait_state "$ra" done && [ "$(field "$ra" verdict)" = follow_ups ] && fx2=$(ctl queue show "$ra" | jq -r ".followups[0]") &&
     [ "$(field "$fx2" state)" = draft ] && [ "$(field "$fx2" fix_of)" = "$ra" ] && [[ "$(field "$ra" verdict_text)" == *"$fx2"* ]] &&
     [ -z "$(git -C "$testbed" branch --merged main --list "queue/$ra*")" ]'
ctl queue drop "$(ctl queue show "$ra" | jq -r ".followups[0]")" >/dev/null
rn=$(ctl queue add --file "$(spec_with "Needs the person" needs-you accept)" --ready | jq -r .id)
check "needs_you is the person's, even with review: accept" \
    'wait_for_field "$rn" verdict needs_you && sleep 1 && [ "$(field "$rn" state)" = review ]'
ctl queue drop "$rn" >/dev/null
rs=$(ctl queue add --file "$(spec_with "You first" silent suggest)" --ready | jq -r .id)
check "while the agent reviews, the item says so" 'wait_for_field "$rs" agent_review reviewing'
ctl queue accept "$rs" >/dev/null
check "accepting first stops the review" \
    '[ "$(field "$rs" state)" = done ] && [ -z "$(field "$rs" verdict)" ] &&
     wait_for "grep -q \"Review stopped: you accepted it first\" \"$(ctl task status "$(field "$rs" task)" | jq -r .file)\""'

# --- sandbox: false; agent panes only add drafts -------------------------------------------
cat >"$scratch/open.md" <<'EOF'
---
title: Unsandboxed
sandbox: false
---
Runs outside the sandbox.
EOF
u=$(ctl queue add --file "$scratch/open.md" --ready | jq -r .id)
wait_state "$u" review >/dev/null
check "sandbox: false runs the worker unsandboxed" '[ "$(ctl pane sandbox-info "$(worker_pane "$u")" | jq -r .sandboxed)" = false ]'
ctl queue drop "$u" >/dev/null
out=$testbed/.sandbox-out
ctl pane split "$host" --sandbox --no-focus --cwd "$testbed" --exec sh -c \
    "'$ctl_bin' queue add --ready 'From a sandboxed pane.' >'$out.json' 2>'$out.err'; echo \"start: \$('$ctl_bin' queue start 2>&1)\" >>'$out'; sleep 30" \
    >/dev/null
for _ in $(seq 1 40); do grep -q '^start:' "$out" 2>/dev/null && break; sleep 0.25; done
sid=$(jq -r '.id // empty' <"$out.json" 2>/dev/null)
check "a sandboxed pane's add --ready makes a draft, and says so" \
    '[ -n "$sid" ] && [ "$(field "$sid" state)" = draft ] && grep -q "always are" "$out.err"'
check "a sandboxed pane can't start the runner" 'grep -q "^start: Not from an agent" "$out"'

ctl queue stop >/dev/null
check "stop: the runner is off" '[ "$(ctl queue status | jq -r .running)" = false ]'

# --- phase 3: the folder watcher, the template, edits, reorder -----------------------------
qdir=$testbed/.cortland/queue
id_titled() { ctl queue list | jq -r --arg t "$1" '[.[] | select(.title == $t)][0].id // empty'; }
wait_titled() { wait_for '[ -n "$(id_titled "'"$1"'")" ]'; }

printf 'Sort search results by date\n\nWhen no sort is given, newest first.\n' >"$qdir/sort-by-date.md"
check "a dropped .md becomes a draft with an id, renamed to <id>.md" \
    'wait_titled "Sort search results by date" && e=$(id_titled "Sort search results by date") &&
     [ ! -e "$qdir/sort-by-date.md" ] && [ -f "$qdir/$e.md" ] && [ "$(field "$e" state)" = draft ]'
e=$(id_titled "Sort search results by date")
printf -- '---\ntitle: Dropped ready\nstate: ready\n---\nSays it is ready.\n' >"$qdir/ready-one.md"
check "a dropped file that says ready is a draft all the same (marking it ready is yours)" \
    'wait_titled "Dropped ready" && [ "$(field "$(id_titled "Dropped ready")" state)" = draft ]'
printf -- '---\ntitle: Dropped stack\nstack: true\n---\n## First\nOne.\n## Second\nTwo.\n' >"$qdir/plan-dropped.md"
check "a dropped stack plan becomes its stack" \
    'wait_titled First && [ -n "$(field "$(id_titled First)" stack)" ] &&
     [ "$(field "$(id_titled Second)" stack)" = "$(field "$(id_titled First)" stack)" ] && [ ! -e "$qdir/plan-dropped.md" ]'
printf -- '---\ntitle: never closes\n' >"$qdir/broken.md"
check "a file that can't be adopted stays, and queue list says why" \
    'wait_for "ctl queue list 2>&1 >/dev/null | grep -q broken.md" && [ -f "$qdir/broken.md" ]'
rm -f "$qdir/broken.md"
tpl=$(ctl queue new)
check "queue new writes the template; unchanged, the watcher leaves it" \
    '[ -f "$tpl" ] && grep -q "s queue" "$tpl" && sleep 1.5 && [ -f "$tpl" ]'
sed -i 's/^title: $/title: From the template/; s/^What to build:$/What to build: a thing/' "$tpl"
check "saved with changes, the template becomes a draft, without its note" \
    'wait_titled "From the template" && [ ! -e "$tpl" ] && ! grep -q "<!--" "$qdir/$(id_titled "From the template").md"'

# Reorder: what starts first.
r1=$(add "First by creation." --title "Order one" --ready)
r2=$(add "Second by creation." --title "Order two" --ready)
ctl queue order "$r2" "$r1" >/dev/null
check "queue order writes order: and the panel order follows it" \
    '[ "$(field "$r2" order)" = 1 ] && [ "$(field "$r1" order)" = 2 ] && grep -qx "order: 1" "$qdir/$r2.md" &&
     [ "$(ctl queue list --state ready | jq -r --arg a "$r1" --arg b "$r2" "[.[] | select(.id == \$a or .id == \$b) | .id] | join(\" \")")" = "$r2 $r1" ]'
ctl pane split "$host" --sandbox --no-focus --cwd "$testbed" --exec sh -c \
    "'$ctl_bin' queue order '$r1' '$r2' >'$out.order' 2>&1; sleep 30" >/dev/null
for _ in $(seq 1 40); do grep -q . "$out.order" 2>/dev/null && break; sleep 0.25; done
check "a sandboxed pane can't reorder" 'grep -q "Not from an agent" "$out.order"'
for x in "$r1" "$r2" "$(id_titled "Dropped ready")" "$(field "$(id_titled First)" stack)" "$(id_titled "From the template")"; do
    ctl queue drop "$x" >/dev/null
done

# An edit is seen: a draft edited to ready in its file starts once the runner is on.
sed -i 's/^state: draft$/state: ready/' "$qdir/$e.md"
ctl queue start >/dev/null
check "an edit to an item file is picked up (a draft edited to ready runs)" 'wait_state "$e" review'
ctl queue stop >/dev/null
ctl queue drop "$e" >/dev/null

echo
echo "queue e2e: $passed passed, $failed failed"
[ "$failed" -eq 0 ]
