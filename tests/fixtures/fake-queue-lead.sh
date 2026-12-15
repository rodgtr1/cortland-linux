#!/bin/bash
# A stand-in for a planning agent as a stack's lead (tests/queue_e2e.sh): it
# says it's an agent (OSC 666), adds an item from its pane (so it leads it),
# and answers each worker question typed into its pane with cortland-ctl
# queue answer. What it's sent goes to <out>/lead-got, the item's id to
# <out>/lead-item, its replies to <out>/lead-answer. Its --worker is left
# out (an agent's pane can't choose what runs): the test sets it after.
#
#   fake-queue-lead.sh <cortland-ctl> <out> <worker command>
ctl=$1
out=$2
worker=$3

printf '\033]666;vte.ext.cortland.agent=busy\033\\'
sleep 0.5
"$ctl" queue add --title "Asks its lead" --worker "$worker" "Ask your lead first, then write a file." |
    jq -r '.id' >"$out/lead-item.tmp" && mv "$out/lead-item.tmp" "$out/lead-item"
echo "leading $(cat "$out/lead-item")"
# At its prompt, as its Stop hook says: Cortland types mail only then. A
# message's last line comes with Enter: its turn starts (busy), then ends.
printf '\033]666;vte.ext.cortland.agent=done\033\\'
while IFS= read -r line; do
    printf '%s\n' "$line" >>"$out/lead-got"
    case "$line" in
        *'</cortland>'*)
            printf '\033]666;vte.ext.cortland.agent=busy\033\\'
            printf '\033]666;vte.ext.cortland.agent=done\033\\'
            ;;
    esac
    case "$line" in
        *'kind="question"'*)
            id=$(grep -o 'queue="q[a-z0-9]*"' <<<"$line" | head -1 | cut -d'"' -f2)
            sleep 0.5
            "$ctl" queue answer "$id" "No, leave the README alone: the plan keeps docs for a later phase." \
                >>"$out/lead-answer" 2>&1
            ;;
    esac
done
