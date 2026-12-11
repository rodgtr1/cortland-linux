#!/bin/bash
# A stand-in for an agent as a queue item's reviewer (tests/queue_e2e.sh): it
# reads the branch's diff as its brief says, looks at the worker's evidence
# (its accept says what it saw there), and gives one verdict with
# cortland-ctl queue verdict, then waits for its pane to close.
#
#   fake-queue-reviewer.sh <mode> <cortland-ctl> <brief…>
#
# Modes:
#   accept          accept, with a sign-off naming the files it read
#   send-back-once  send the first review back, accept the next
#   follow-ups      add a fix item (--fix-of), then follow_ups naming it
#   needs-you       leave it to the person
#   silent          never give a verdict (the person acts first)
mode=${1:-accept}
ctl=${2:-cortland-ctl}
brief=${!#}
item=$(grep -o 'Review queue item q[a-z0-9]*' <<<"$brief" | head -1 | awk '{print $4}')
range=$(grep -o 'git diff [^ ]*\.\.\.[^ ]*' <<<"$brief" | head -1 | awk '{print $3}')
range=${range%:}
files=$(git diff --name-only "$range" 2>/dev/null | tr '\n' ' ')
# The worker's evidence folder, from the brief: what it can see there, and
# whether it can write it (it mustn't).
evidence=$(grep -o 'evidence are in [^ ]*' <<<"$brief" | head -1 | awk '{print $4}')
shots=$(ls "$evidence" 2>/dev/null | tr '\n' ' ')
if touch "$evidence/by-reviewer" 2>/dev/null; then rm -f "$evidence/by-reviewer"; ev_rw=writable; else ev_rw=read-only; fi
seen="evidence: ${shots:-none}($ev_rw)"
echo "fake reviewer for $item ($mode): $range: $files"

verdict() { "$ctl" queue verdict "$item" "$1" "$2"; echo; }
case "$mode" in
    accept) verdict accept "Accepted. Read $range: ${files:-no files}; it does what the spec asks. $seen" ;;
    send-back-once)
        if [ "$("$ctl" queue show "$item" | jq -r '.review_round // 1')" = 1 ]; then
            verdict send_back "Write one more line in queue-$item.txt, please."
        else
            verdict accept "Accepted on review 2. Read $range: ${files:-no files}."
        fi
        ;;
    follow-ups)
        fix=$("$ctl" queue add --fix-of "$item" "The reviewer found a gap in $item: cover it." | jq -r .id)
        verdict follow_ups "Accepted with a follow-up: $fix covers the gap."
        ;;
    needs-you) verdict needs_you "This changes the interface and there are no screenshots: the person should look." ;;
    silent) ;;
esac
while true; do sleep 3600; done
