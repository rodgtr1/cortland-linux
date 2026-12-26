#!/bin/sh
# The inside of packaging/appimage/smoke-test.sh: runs in a clean distro
# container as root, sets up a desktop's worth of libraries (no Qt), then
# runs the checks as an ordinary user.
set -eu

if [ "$(id -u)" = 0 ] && [ -z "${SMOKE_AS_USER:-}" ]; then
    . /etc/os-release
    echo "=== $PRETTY_NAME"
    if command -v apt-get >/dev/null 2>&1; then
        export DEBIAN_FRONTEND=noninteractive
        apt-get update -qq
        # What a desktop install has anyway; deliberately no Qt.
        apt-get install -y -qq --no-install-recommends curl ca-certificates python3 procps bash \
            libgl1 libegl1 libopengl0 libfontconfig1 libfreetype6 libxkbcommon0 libdbus-1-3 libglib2.0-0 \
            >/dev/null
    else
        dnf install -y -q curl python3 procps-ng bash util-linux shadow-utils which \
            mesa-libGL mesa-libEGL libglvnd-opengl fontconfig freetype libxkbcommon dbus-libs glib2 >/dev/null
    fi
    if ldconfig -p | grep -q 'libQt6'; then
        echo "FAIL: this container has Qt 6 installed; the test needs a host without it" >&2
        exit 1
    fi
    echo "ok: no Qt 6 on the host"
    useradd -m -s /bin/bash tester
    exec runuser -u tester -- env SMOKE_AS_USER=1 HOME=/home/tester APPIMAGE_NAME="$APPIMAGE_NAME" sh "$0"
fi

pass() { echo "ok: $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

cd "$HOME"
export QT_QPA_PLATFORM=offscreen QT_FORCE_STDERR_LOGGING=1 LANG=C.UTF-8
unset XDG_RUNTIME_DIR XDG_DATA_HOME
RT="$HOME/.local/share/cortland/runtime"
S=/tmp/cs
mkdir -p "$S"
chmod 700 "$S"
export CORTLAND_SOCKET_PATH="$S/c.sock"
DSOCK="$S/c-cortlandd.sock"

cp "/in/$APPIMAGE_NAME" "$HOME/Cortland.AppImage"
chmod +x "$HOME/Cortland.AppImage"

cat >"$S/script" <<EOF
sleep 4000
run $HOME/.local/bin/cortland-ctl ping > $S/ping.txt 2>&1; echo "exit \$?" >> $S/ping.txt
sleep 2500
run echo pane-alive > $S/pane.txt
sleep 1500
quit
EOF

# The pid of a process running an executable from under $1.
pid_running_from() {
    for p in /proc/[0-9]*; do
        case "$(readlink "$p/exe" 2>/dev/null)" in "$1"/*) echo "${p#/proc/}"; return 0 ;; esac
    done
    return 1
}

run_app() { # label, command...
    label="$1"
    shift
    rm -f "$S/ping.txt" "$S/pane.txt"
    if ! timeout 90 "$@" --script "$S/script" >"$S/$label.log" 2>&1; then
        tail -n 40 "$S/$label.log" >&2
        fail "$label: the app didn't run its script and quit"
    fi
    grep -q pane-alive "$S/pane.txt" 2>/dev/null || { tail -n 40 "$S/$label.log" >&2; fail "$label: no pane ran"; }
    pass "$label: started offscreen, opened a pane"
    grep -q '^exit 0' "$S/ping.txt" || { cat "$S/ping.txt" >&2; fail "$label: cortland-ctl ping"; }
    pass "$label: cortland-ctl ping from ~/.local/bin answered ($(head -n1 "$S/ping.txt"))"
}

check_daemon() { # label, expected runtime folder
    pid="$(pid_running_from "$2")" || fail "$1: no cortlandd running from $2 after the app quit"
    pass "$1: cortlandd (pid $pid) outlived the app, running from $(readlink "/proc/$pid/exe")"
    "$2/cortlandd" --socket "$DSOCK" --session-count >/dev/null || fail "$1: cortlandd doesn't answer on $DSOCK"
    pass "$1: cortlandd answers ($("$2/cortlandd" --socket "$DSOCK" --session-count) sessions held)"
}

stop_daemon() {
    "$RT/current/cortlandd" --socket "$DSOCK" --stop >/dev/null 2>&1 || true
    i=0
    while pid_running_from "$RT" >/dev/null && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
}

# --- 1-3: the AppImage itself, no FUSE (as on a host without libfuse) ----
"$HOME/Cortland.AppImage" --appimage-extract-and-run --version >/dev/null || fail "AppImage --version"
run_app appimage "$HOME/Cortland.AppImage" --appimage-extract-and-run
# The bundle vanishes when a FUSE-mounted AppImage quits; extract-and-run
# may leave its copy, so remove it to be sure nothing runs from it.
for d in /tmp/appimage_extracted_*; do
    [ -d "$d" ] || continue
    pid_running_from "$d" >/dev/null && fail "something still runs from the bundle $d"
done
rm -rf /tmp/appimage_extracted_*
pass "appimage: nothing runs from the bundle after quitting; bundle removed"
BUILD="$(readlink "$RT/current")"
[ -n "$BUILD" ] && [ -f "$RT/$BUILD/.complete" ] || fail "no staged runtime in $RT"
pass "appimage: runtime staged at $RT/$BUILD"
check_daemon appimage "$RT/$BUILD"

for h in cortland-ctl cortland-agent-status cortland-telemetry; do
    f="$HOME/.local/bin/$h"
    [ -x "$f" ] || fail "$f missing"
    if ldd "$f" 2>&1 | grep -qi 'qt\|icu\|not found'; then ldd "$f" >&2; fail "$h links Qt/ICU or misses a library"; fi
done
"$HOME/.local/bin/cortland-ctl" 2>&1 </dev/null | grep -qi usage || fail "cortland-ctl (usage)"
echo '{}' | timeout 5 "$HOME/.local/bin/cortland-agent-status" idle >/dev/null 2>&1 ||
    fail "cortland-agent-status"
pass "helpers in ~/.local/bin are static (no Qt, no ICU) and run"
if ldd "$RT/$BUILD/cortlandd" 2>&1 | grep -qi 'qt\|icu\|not found'; then fail "cortlandd links Qt/ICU"; fi
pass "cortlandd is static (no Qt, no ICU)"
[ -x "$RT/$BUILD/cortland-sandbox-net" ] || fail "no cortland-sandbox-net beside cortlandd"
"$RT/$BUILD/cortland-sandbox-net" 2>&1 | grep -q '^usage:' || fail "cortland-sandbox-net doesn't run"
pass "cortland-sandbox-net is beside cortlandd and runs"

# What the bundled Qt still wants from the host (for the report).
mkdir -p "$S/x" && (cd "$S/x" && "$HOME/Cortland.AppImage" --appimage-extract >/dev/null)
missing="$(find "$S/x/squashfs-root/usr" -name '*.so*' -o -path '*/usr/bin/cortland' | while read -r f; do
    ldd "$f" 2>/dev/null | sed -n 's/^[[:space:]]*\([^ ]*\) => not found.*/\1/p'
done | sort -u | tr '\n' ' ')"
echo "info: host libraries the bundle's plugins would want but this container lacks: ${missing:-none}"
ldd "$S/x/squashfs-root/usr/bin/cortland" | grep -q 'not found' && fail "cortland itself misses a library" || true
rm -rf "$S/x"
stop_daemon
pid_running_from "$RT" >/dev/null && fail "cortlandd --stop didn't stop it"
rm -rf "$HOME/.local" "$HOME/.config/cortland"

# --- 4: install.sh --------------------------------------------------------
python3 -m http.server 8765 --bind 127.0.0.1 --directory /in >/dev/null 2>&1 &
HTTP=$!
trap 'kill $HTTP 2>/dev/null || true' EXIT
i=0
until curl -fsS -o /dev/null http://127.0.0.1:8765/ || [ $i -ge 50 ]; do sleep 0.1; i=$((i + 1)); done
URL="http://127.0.0.1:8765/$APPIMAGE_NAME"

sh /install.sh --url "$URL" | sed 's/^/  | /'
APPS="$HOME/.local/share/cortland/app"
[ -x "$HOME/.local/bin/cortland" ] || fail "install: no ~/.local/bin/cortland"
[ -L "$APPS/current" ] && [ -x "$APPS/current/AppRun" ] || fail "install: no app/current"
[ -f "$HOME/.local/share/applications/cortland.desktop" ] || fail "install: no desktop file"
grep -q "^Exec=$HOME/.local/bin/cortland" "$HOME/.local/share/applications/cortland.desktop" || fail "install: desktop Exec"
[ -f "$HOME/.local/share/icons/hicolor/512x512/apps/cortland.png" ] || fail "install: no icon"
"$HOME/.local/bin/cortland" --version | grep -q 'cortland' || fail "install: cortland --version"
pass "install: installed $(readlink "$APPS/current") ($("$HOME/.local/bin/cortland" --version | tr -d '\n'))"

run_app installed "$HOME/.local/bin/cortland"
BUILD="$(readlink "$RT/current")"
check_daemon installed "$RT/$BUILD"

# An upgrade, as far as the daemon can tell: a different build id. The new
# window takes the daemon over with the new runtime's cortlandd, and the old
# runtime folder goes once nothing runs from it.
NEXT="$BUILD-next"
OLD_PID="$(pid_running_from "$RT/$BUILD")"
run_app upgrade env CORTLAND_DAEMON_BUILD_ID="$NEXT" "$HOME/.local/bin/cortland"
check_daemon upgrade "$RT/$NEXT"
# (A zombie counts as gone: it has exited, nothing has reaped it yet.)
[ -r "/proc/$OLD_PID/stat" ] && [ "$(cut -d' ' -f3 "/proc/$OLD_PID/stat")" != Z ] &&
    fail "upgrade: the old cortlandd ($OLD_PID) still runs"
pass "upgrade: the new build's cortlandd took over; the old one exited"
[ ! -e "$RT/$BUILD" ] || fail "upgrade: old runtime $RT/$BUILD wasn't pruned"
pass "upgrade: old runtime folder pruned; current -> $(readlink "$RT/current")"

# Re-running install.sh: same build is kept; an older build folder nothing
# runs from is pruned.
mkdir -p "$APPS/0.0.1-old" && touch "$APPS/0.0.1-old/AppRun"
sh /install.sh --url "$URL" | sed 's/^/  | /'
[ ! -e "$APPS/0.0.1-old" ] || fail "reinstall: old app folder wasn't pruned"
[ -x "$APPS/current/AppRun" ] || fail "reinstall: current lost"
pass "reinstall/upgrade: kept the current build, pruned the unused old one"

# A bad checksum is refused.
mkdir -p "$S/bad" && cp "/in/$APPIMAGE_NAME" "$S/bad/" && echo "0000  x" >"$S/bad/$APPIMAGE_NAME.sha256"
(cd "$S/bad" && python3 -m http.server 8766 --bind 127.0.0.1 >/dev/null 2>&1) &
BAD=$!
sleep 1
if sh /install.sh --url "http://127.0.0.1:8766/$APPIMAGE_NAME" >/dev/null 2>&1; then fail "a bad checksum was accepted"; fi
kill $BAD 2>/dev/null || true
pass "install.sh refuses a checksum mismatch"

sh /install.sh --uninstall | sed 's/^/  | /'
for f in "$HOME/.local/bin/cortland" "$HOME/.local/bin/cortland-ctl" "$HOME/.local/bin/cortland-agent-status" \
    "$HOME/.local/bin/cortland-telemetry" "$APPS" "$RT" \
    "$HOME/.local/share/applications/cortland.desktop" "$HOME/.local/share/icons/hicolor/512x512/apps/cortland.png"; do
    [ ! -e "$f" ] && [ ! -L "$f" ] || fail "uninstall left $f"
done
sleep 0.5
pid_running_from "$HOME/.local/share/cortland" >/dev/null && fail "uninstall: cortlandd still running"
pass "uninstall: removed everything it installed and stopped cortlandd"
echo "=== all checks passed"
