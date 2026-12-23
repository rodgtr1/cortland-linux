#!/bin/bash
# A stand-in for an agent as a queue worker (tests/queue_e2e.sh): it says it's
# an agent (OSC 666, as an agent's hook does), works in its worktree, commits,
# and reports with cortland-ctl. Messages typed into its pane (send back, the
# checks' failures, an answer) start its next round.
#
#   fake-queue-worker.sh <mode> <cortland-ctl> <brief…>
#
# Modes:
#   pass        write a file, commit, report; each message: another commit, report
#   fail-once   first round leaves FAIL (the testbed's check fails); the next
#               round removes it
#   fail-always every round leaves FAIL
#   ask         ask a question first, and start work once the answer comes
#   exit        exit with code 3 at once
#   hang        keep working and never report (a running item, for screenshots,
#               timeouts and budgets)
#   prompt      stop at a "prompt" (agent state ready); a key in the pane goes on
#   limit       print a usage limit and end its turn; a message goes on
#   api-error   print an API error and end its turn; a message goes on
#   denied:DIR  write in DIR, else in /usr (a read-only file system in the sandbox)
#               and end its turn; once DIR is writable (allowed), work
#   fixof       add a fix item for the first item in its handoff, then work
#
# Commits use whatever identity git has (Cortland passes the person's in), and
# each report says what the worker could see at its start: whether its
# worktree was trusted in its ~/.claude.json, whether its task file could be
# read, and who its commits are by; and the evidence it saved each round (a
# round-N.png in the evidence folder its brief names, or none).
mode=${1:-pass}
ctl=${2:-cortland-ctl}
brief=${!#}
item=$(grep -o 'Do queue item q[a-z0-9]*' <<<"$brief" | head -1 | awk '{print $4}')
[ -n "$item" ] || item=unknown
taskfile=$(grep -o 'The task file [^ ]* has' <<<"$brief" | head -1 | awk '{print $4}')
# The item's evidence folder, from the brief: each round saves a "screenshot" there.
evidence=$(grep -o 'other evidence of your work in [^ ]*' <<<"$brief" | head -1 | awk '{print $7}')

agent() { printf '\033]666;vte.ext.cortland.agent=%s\033\\' "$1"; }
commit() { git commit -qam "$1" >/dev/null 2>&1 || { git add -A && git commit -qm "$1"; }; }
# One message: like an agent, it waits at its prompt (done, as its Stop
# hook says) until a message is submitted: Cortland types mail only then,
# and Enter completes its last line. `await any`: at a prompt you answer in
# the pane (it stays ready), any line will do.
await() {
    local line
    [ "${1:-}" = any ] || agent done
    while :; do
        read -r line || exit 0
        [ "${1:-}" = any ] && break
        case "$line" in *'</cortland>'*) break ;; esac
    done
    agent busy
}

trusted=$(jq -r --arg p "$PWD" '.projects[$p].hasTrustDialogAccepted // false' ~/.claude.json 2>/dev/null)
[ -r "$taskfile" ] && grep -q "$item" "$taskfile" && tf=readable || tf=unreadable
seen="trusted=${trusted:-none} taskfile=$tf"

round=0
work() {
    round=$((round + 1))
    echo "$item round $round" >>"queue-$item.txt"
    git add "queue-$item.txt"
    case "$mode" in
        fail-always) touch FAIL; git add FAIL ;;
        fail-once) if [ $round -eq 1 ]; then touch FAIL; git add FAIL; else git rm -q -f FAIL 2>/dev/null; rm -f FAIL; fi ;;
    esac
    commit "$item: round $round"
    shot=none
    if [ -n "$evidence" ] && printf 'PNG round %s\n' "$round" >"$evidence/round-$round.png" 2>/dev/null; then
        shot=$evidence/round-$round.png
    fi
    author=$(git log -1 --format='%an <%ae>')
    "$ctl" report "Round $round of $item done: wrote queue-$item.txt and committed. $seen author=$author evidence=$shot" >/dev/null
    echo "reported round $round"
}

agent busy
echo "fake worker for $item ($mode) in $PWD"
case "$mode" in
    exit) echo "giving up"; exit 3 ;;
    hang) echo "working on it"; while true; do sleep 3600; done ;;
    ask) "$ctl" ask "Should $item touch the README too?" >/dev/null; echo "asked"; await ;;
    prompt) echo "Allow this command? 1. Yes  2. No"; agent ready; await any ;;
    limit) echo "You've hit your limit · resets 3pm"; await ;;
    api-error) echo "  ⎿  API Error: Can't reach the API server"; await ;;
    denied:*)
        dir=${mode#denied:}
        if [ "${CORTLAND_SANDBOX:-}" = 1 ] && ! touch "$dir/written-by-$item" 2>/dev/null; then
            touch /usr/queue-denied-$item
            await
        fi
        ;;
    fixof)
        dep=$(grep -o '^### q[a-z0-9]*' <<<"$brief" | head -1 | awk '{print $2}')
        "$ctl" queue add --fix-of "$dep" "The fake worker found a bug in $dep." >/dev/null 2>&1
        echo "added a fix for $dep"
        ;;
esac
work
while true; do
    await
    work
done
