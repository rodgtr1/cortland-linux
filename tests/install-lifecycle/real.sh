#!/usr/bin/env bash
# Install lifecycle, real-release tier: the repository's install.sh with two
# real Cortland AppImages, and the real app and cortlandd started offscreen
# between steps: fresh install, repeat install, upgrade with a window still
# open, daemon takeover, pinned rollback, uninstall with the daemon running.
#
#   tests/install-lifecycle/real.sh [--keep] DIR
#
# DIR holds two or more Cortland-<version>-x86_64.AppImage files, each with
# its .sha256 (as on the GitHub release). The oldest is the "previous"
# release, the newest the upgrade. For example:
#
#   d=$(mktemp -d); for v in 0.1.4 0.1.5; do for f in Cortland-$v-x86_64.AppImage{,.sha256}; do
#     curl -fsSLo "$d/$f" https://github.com/rodgtr1/cortland-linux/releases/download/v$v/$f; done; done
#   (cd "$d" && sha256sum -c ./*.sha256) && tests/install-lifecycle/real.sh "$d"
#
# Runs on the host, x86_64, with the libraries a desktop has (libGL, EGL,
# fontconfig, xkbcommon); no Qt, root, FUSE or network needed. It is sealed
# like the fixture tier (see lib.sh): a throwaway HOME and XDG folders,
# private control and daemon sockets, a fake curl serving DIR at the GitHub
# URLs install.sh asks for, no sudo or pacman on PATH, and the app with
# QT_QPA_PLATFORM=offscreen and no Wayland, X11, D-Bus or Hyprland variables.
# It never touches the host's Cortland, its daemon or its sessions.
#
# Arch is not covered here (it builds from source with makepkg and installs
# with sudo); see docs/linux-install-lifecycle.md for that procedure.

HERE="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
. "$HERE/lib.sh"

DIR=""
for a in "$@"; do
    case "$a" in
        --keep) KEEP=1 ;;
        -h|--help) sed -n '2,27p' "$0"; exit 0 ;;
        -*) echo "unknown option $a" >&2; exit 2 ;;
        *) DIR="$a" ;;
    esac
done
[ -n "$DIR" ] && [ -d "$DIR" ] || { echo "usage: $0 [--keep] DIR (two or more release AppImages with .sha256)" >&2; exit 2; }
[ "$(uname -m)" = x86_64 ] || { echo "real.sh: the AppImages are x86_64 only" >&2; exit 2; }
DIR="$(CDPATH= cd -- "$DIR" && pwd)"
mapfile -t VERSIONS < <(cd "$DIR" && ls Cortland-*-x86_64.AppImage 2>/dev/null | sed 's/^Cortland-//; s/-x86_64.AppImage$//' | sort -V)
[ "${#VERSIONS[@]}" -ge 2 ] || { echo "real.sh: need two AppImages in $DIR, found ${#VERSIONS[@]}" >&2; exit 2; }
A="${VERSIONS[0]}"
B="${VERSIONS[${#VERSIONS[@]}-1]}"
for v in "$A" "$B"; do
    (cd "$DIR" && sha256sum -c --quiet "Cortland-$v-x86_64.AppImage.sha256") || { echo "real.sh: $v fails its checksum" >&2; exit 2; }
done

DEFECTS=0
defect() { DEFECTS=$((DEFECTS + 1)); printf 'DEFECT: %s\n' "$*"; }

trap cleanup_world EXIT
trap 'exit 130' INT TERM
make_world
for v in "$A" "$B"; do
    mkdir -p "$T/net/releases/v$v"
    ln -s "$DIR/Cortland-$v-x86_64.AppImage" "$DIR/Cortland-$v-x86_64.AppImage.sha256" "$T/net/releases/v$v/"
done
printf 'v%s\n' "$B" >"$T/net/latest"
DSOCK="$T/run/d.sock"
echo "world: $T (HOME=$H); previous release $A, upgrade $B"

# Runs the installed app offscreen with a script: wait, ping from a pane,
# wait HOLD ms, quit. (No busy pane: quitting with a running command asks
# for confirmation, which nobody answers offscreen.) In the
# background with BG=1 (pid in $APP_PID).
app_script() { # hold-ms
    cat >"$T/script" <<EOF
sleep 4000
run $BIN/cortland-ctl ping > $T/ping.txt 2>&1; echo "exit \$?" >> $T/ping.txt
sleep $1
quit
EOF
}
run_app() { # label hold-ms
    local label="$1" e=()
    app_script "$2"
    rm -f "$T/ping.txt"
    mapfile -t e < <(world_env)
    (cd "$H" && exec setsid env -i "${e[@]}" timeout -s KILL $(($2 / 1000 + 40)) "$BIN/cortland" --script "$T/script" >"$T/log/app-$label.log" 2>&1) &
    APP_PID=$!
    if [ -z "${BG:-}" ]; then
        wait "$APP_PID"; local rc=$?
        [ "$rc" = 0 ] && pass "$label: the real app ran its script offscreen and quit" ||
            { fail "$label: the app exited $rc"; tail -n 20 "$T/log/app-$label.log" | sed 's/^/    /'; }
        ping_ok "$label"
    fi
}
ping_ok() {
    if grep -q '^exit 0' "$T/ping.txt" 2>/dev/null; then pass "$1: cortland-ctl ping from a pane answered ($(head -n1 "$T/ping.txt"))"
    else fail "$1: cortland-ctl ping"; cat "$T/ping.txt" 2>/dev/null | sed 's/^/    /'; fi
}
wait_for() { # seconds, command...
    local n=$(($1 * 10)); shift
    while ! "$@"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.1; done
}
daemon_pid() { pid_running_from "$RT" 2>/dev/null; }
sessions() { "$RT/current/cortlandd" --socket "$DSOCK" --session-count 2>/dev/null || echo "?"; }
build_of() { cat "$APPS/current/usr/share/cortland/portable" 2>/dev/null; }

# ------------------------------------------------------------ fresh install
section "Fresh install of v$A (pinned)"
seed_settings real
inst --version "v$A"
BA="$(build_of)"
check "exits 0, SHA-256 checked" sh -c "[ $RC = 0 ]" && check "  ...SHA-256 ok" has "SHA-256 ok"
check "app/current -> $BA, launcher, desktop entry and icon" installed_ok "$BA"
in_world() { local e=(); mapfile -t e < <(world_env); (cd "$H" && env -i "${e[@]}" "$@"); }
VER="$(in_world timeout 30 "$BIN/cortland" --version 2>&1 | head -n1)"
check "launcher runs it ($VER)" sh -c "printf '%s' '$VER' | grep -qi cortland"
for h in cortland-ctl cortland-agent-status cortland-telemetry; do
    check "helper $h links to app/current/usr/bin/$h" [ "$(readlink "$BIN/$h")" = "$APPS/current/usr/bin/$h" ]
done

section "Repeat install of v$A"
inst --version "v$A"
check "exits 0, build already installed" has "already installed"
check "still installed" installed_ok "$BA"

section "First start of v$A (real app, offscreen)"
run_app "start-$A" 1500
D1="$(daemon_pid)" || D1=""
check "cortlandd outlived the app, running from runtime/$BA (pid ${D1:-none})" sh -c "[ -n '$D1' ] && readlink /proc/$D1/exe | grep -q '$RT/$BA/cortlandd'"
check "runtime/current -> $BA with .complete" sh -c "[ \"\$(readlink '$RT/current')\" = '$BA' ] && [ -f '$RT/$BA/.complete' ]"
note "sessions the daemon holds after quit: $(sessions)"
for h in cortland-ctl cortland-agent-status cortland-telemetry; do
    if [ -L "$BIN/$h" ]; then note "$h: still a link -> $(readlink "$BIN/$h")"; else note "$h: a copy (cmp runtime/current: $(cmp -s "$BIN/$h" "$RT/current/$h" && echo same || echo differs))"; fi
done
extra="$(cd "$BIN" && ls | grep -vxE 'cortland|cortland-ctl|cortland-agent-status|cortland-telemetry' | tr '\n' ' ')"
[ -z "$extra" ] || note "other files the app put in ~/.local/bin: $extra"
check "settings untouched" preserved_ok

# ------------------------------------------- upgrade with a window open
section "Upgrade to the latest (v$B) while a v$A window is open"
BG=1 run_app "window-$A" 25000
W="$APP_PID"
if wait_for 40 grep -qs '^exit' "$T/ping.txt"; then ping_ok "window-$A"; else fail "window-$A: no ping within 40 s"; fi
inst
BB="$(build_of)"
check "exits 0, app/current -> $BB" sh -c "[ $RC = 0 ]" && check "  ...installed" installed_ok "$BB"
check "kept $BA while its window runs" sh -c "[ -d '$APPS/$BA' ]" && check "  ...and said so" has "keeping $BA (still running)"
if has "Cortland is running: quit and reopen"; then pass "told the person to quit and reopen"
else note "no 'Cortland is running' line: pgrep -x cortland didn't see the window (its process name is the AppRun's target)"; fi
check "the v$A daemon still runs (no takeover until a v$B window starts)" sh -c "[ -n '$D1' ] && [ -r /proc/$D1/stat ]"
if wait_for 90 sh -c "! kill -0 $W 2>/dev/null"; then pass "the v$A window quit"; else fail "the v$A window didn't quit in 90 s"; kill -9 "$W" 2>/dev/null; fi
wait "$W" 2>/dev/null

section "First start of v$B: daemon takeover"
S_BEFORE="$(sessions)"
run_app "start-$B" 1500
D2="$(daemon_pid)" || D2=""
check "a cortlandd runs from runtime/$BB (pid ${D2:-none})" sh -c "[ -n '$D2' ] && readlink /proc/$D2/exe | grep -q '$RT/$BB/cortlandd'"
check "the v$A daemon (pid $D1) exited: taken over" gone "$D1"
check "runtime/$BA pruned once nothing ran from it" sh -c "[ ! -e '$RT/$BA' ]"
note "sessions before takeover: $S_BEFORE, after: $(sessions)"
check "settings untouched" preserved_ok
inst
check "re-install prunes app/$BA now that its window is gone" sh -c "[ ! -e '$APPS/$BA' ]"

# ------------------------------------------------------- pinned rollback
section "Pinned rollback to v$A"
inst --version "v$A"
check "exits 0, app/current -> $BA" sh -c "[ $RC = 0 ]" && check "  ...installed" installed_ok "$BA"
check "app/$BB pruned (nothing runs from it)" sh -c "[ ! -e '$APPS/$BB' ]"
check "the v$B daemon still runs until a v$A window starts" sh -c "[ -r /proc/$D2/stat ]"
run_app "rollback-$A" 1500
D3="$(daemon_pid)" || D3=""
check "v$A's cortlandd took over from v$B's (pid ${D3:-none})" sh -c "[ -n '$D3' ] && readlink /proc/$D3/exe | grep -q '$RT/$BA/cortlandd'"
check "the v$B daemon exited" gone "$D2"
check "runtime/$BB pruned" sh -c "[ ! -e '$RT/$BB' ]"
check "settings untouched" preserved_ok

# --------------------------------------------- failed download, checksum
section "A corrupted download is refused"
mkdir -p "$T/net/releases/v$B-bad"
cp "$DIR/Cortland-$B-x86_64.AppImage.sha256" "$T/net/releases/v$B-bad/"
head -c 1048576 "$DIR/Cortland-$B-x86_64.AppImage" >"$T/net/releases/v$B-bad/Cortland-$B-x86_64.AppImage"
mv "$T/net/releases/v$B" "$T/net/releases/v$B-good"; mv "$T/net/releases/v$B-bad" "$T/net/releases/v$B"
inst --version "v$B"
check "a truncated AppImage fails its checksum, install unchanged" sh -c "[ $RC != 0 ]" && check "  ...message" has "checksum mismatch" && check "  ...still $BA" installed_ok "$BA"
mv "$T/net/releases/v$B" "$T/net/releases/v$B-bad"; mv "$T/net/releases/v$B-good" "$T/net/releases/v$B"

# --------------------------------------------------------------- uninstall
section "Uninstall with the daemon running and agent hooks present"
seed_hooks
inst --uninstall --yes
check "exits 0" [ "$RC" = 0 ]
check "says it stops cortlandd" has "stopping cortlandd"
check "the daemon (pid $D3) stopped" wait_gone "$D3"
check "nothing runs from the install" sh -c "! (for p in /proc/[0-9]*; do case \"\$(readlink \$p/exe 2>/dev/null)\" in '$ROOT'/*) exit 0;; esac; done; exit 1)"
check "launcher, app, runtime, desktop entry, icon removed" removed_ok
check "cortland-ctl, cortland-agent-status, cortland-telemetry removed" helpers_absent
check "warned about the agent hooks, which stay" has "Cortland's agent hooks stay in:"
check "agent hooks untouched" [ "$(hooks_sum)" = "$HOOKS_SUM" ]
check "settings, state and sessions kept" preserved_ok
left="$(cd "$BIN" 2>/dev/null && ls | tr '\n' ' ')"
if [ -n "$left" ]; then defect "uninstall left in ~/.local/bin: $left"; else pass "~/.local/bin is empty"; fi
note "left in $ROOT: $(cd "$ROOT" && ls -A | tr '\n' ' ')"

printf '\n%s defect(s) reported\n' "$DEFECTS"
summary
