# Shared by tests/install-lifecycle/fixture.sh and real.sh. Sourced, not run.
#
# Everything runs install.sh inside a sealed world under one temporary folder:
#
#   $T/home              HOME (and every XDG_* folder under it)
#   $T/run               XDG_RUNTIME_DIR, the control and daemon sockets
#   $T/bin               PATH: links to the few system tools install.sh needs,
#                        plus fakes for curl, sudo, pacman, makepkg, git, gcc
#   $T/net               what the fake curl serves for github.com and
#                        raw.githubusercontent.com (no real network)
#   $T/log               every fake's call log
#
# Guards, because install.sh is real and Cortland may be running on the host:
# - PATH holds no real sudo, pacman, makepkg or curl, so nothing can install
#   a package or reach the network; the fakes log every call.
# - CORTLAND_SOCKET_PATH, CORTLAND_DAEMON_SOCKET and XDG_RUNTIME_DIR point
#   into $T/run, so `cortlandd --stop` (which uninstall runs, and which by
#   default targets $XDG_RUNTIME_DIR/cortland/cortlandd.sock) can't reach the
#   host's daemon or its sessions.
# - Commands run under `env -i` with an explicit environment and `setsid`
#   (no controlling terminal, so install.sh never prompts) unless a test
#   gives it a pseudo-terminal on purpose.
# - The host's processes are never signalled: install.sh's /proc scans only
#   kill executables under $T/home.

set -u

REPO_ROOT="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
INSTALL_SH="${INSTALL_SH:-$REPO_ROOT/install.sh}"
GH="https://github.com/rodgtr1/cortland-linux"
RAW="https://raw.githubusercontent.com/rodgtr1/cortland-linux"

PASSES=0
FAILS=0
pass() { PASSES=$((PASSES + 1)); printf 'ok:   %s\n' "$*"; }
fail() { FAILS=$((FAILS + 1)); printf 'FAIL: %s\n' "$*"; }
note() { printf 'note: %s\n' "$*"; }
section() { printf '\n=== %s\n' "$*"; }
check() { # description, command...
    local d="$1"; shift
    if "$@"; then pass "$d"; else fail "$d"; fi
}
absent() { [ ! -e "$1" ] && [ ! -L "$1" ]; }

# The world. A short path: sockets must fit AF_UNIX's 108 bytes.
make_world() {
    local base="${TMPDIR:-/tmp}"
    [ -w "$base" ] || base=/tmp
    T="$(mktemp -d "$base/cil.XXXXXX")"
    H="$T/home"
    mkdir -p "$H" "$T/run" "$T/bin" "$T/net" "$T/log" "$T/fx"
    chmod 700 "$T/run"
    DATA="$H/.local/share"
    ROOT="$DATA/cortland"
    APPS="$ROOT/app"
    RT="$ROOT/runtime"
    BIN="$H/.local/bin"
    DESKTOP="$DATA/applications/cortland.desktop"
    ICON="$DATA/icons/hicolor/512x512/apps/cortland.png"
    link_system_tools
    write_fakes
}

link_system_tools() {
    local t p
    for t in sh bash cat cut head tail mkdir mktemp rm mv ln chmod cp readlink dirname basename sed grep \
        tr printf id uname sleep cmp sha256sum env timeout pgrep ls find touch wc sort awk stat setsid \
        script true false tee date; do
        p="$(PATH=/usr/bin:/bin command -v "$t" 2>/dev/null)" || { note "no $t on this host"; continue; }
        ln -sf "$p" "$T/bin/$t"
    done
}

write_fakes() {
    # curl: serves $T/net, refuses everything else. Handles the two call
    # shapes install.sh uses: `-fsSL --retry 3 -o OUT URL` and
    # `-fsSLI -o /dev/null -w '%{url_effective}' URL`.
    cat >"$T/bin/curl" <<EOF
#!/bin/sh
NET="$T/net"
LOG="$T/log/curl.log"
out=""; fmt=""; url=""
while [ \$# -gt 0 ]; do
    case "\$1" in
        -o) out="\$2"; shift 2 ;;
        -w) fmt="\$2"; shift 2 ;;
        --retry) shift 2 ;;
        -*) shift ;;
        *) url="\$1"; shift ;;
    esac
done
echo "\$url" >>"\$LOG"
case "\$url" in
    $GH/releases/latest)
        tag="\$(cat "\$NET/latest" 2>/dev/null)" || exit 22
        [ -n "\$fmt" ] && printf '%s' "$GH/releases/tag/\$tag"
        exit 0 ;;
    $GH/releases/download/*) f="\$NET/releases/\${url#$GH/releases/download/}" ;;
    $RAW/*) f="\$NET/raw/\${url#$RAW/}" ;;
    http://fixtures.invalid/*) f="\$NET/url/\${url#http://fixtures.invalid/}" ;;
    *) echo "fake curl: network blocked: \$url" >&2; echo "BLOCKED \$url" >>"\$LOG"; exit 7 ;;
esac
[ -f "\$f" ] || exit 22
if [ -n "\$out" ] && [ "\$out" != /dev/null ]; then cp "\$f" "\$out"; fi
exit 0
EOF
    # sudo: logs, then runs the (fake) command. Real sudo is never on PATH.
    cat >"$T/bin/sudo" <<EOF
#!/bin/sh
echo "sudo \$*" >>"$T/log/sudo.log"
exec "\$@"
EOF
    # pacman: a one-package database in $T/pacman. The package's files are
    # under $T/pkgroot (its usr/bin helpers, so uninstall can compare copies
    # with them); -Qlq lists them by their $T/pkgroot path, not /usr/bin.
    cat >"$T/bin/pacman" <<EOF
#!/bin/sh
DB="$T/pacman"
PKGROOT="$T/pkgroot"
echo "pacman \$*" >>"$T/log/pacman.log"
case "\$1" in
    -Qq) [ -f "\$DB/\$2" ] ;;
    -Qlq) [ -f "\$DB/\$2" ] && find "\$PKGROOT" -type f | sort ;;
    -R) # A test's stand-in for what happens while pacman -R waits for an answer.
        [ -x "$T/during-pacman-R" ] && "$T/during-pacman-R"
        for a; do case "\$a" in -*) ;; *) [ "\$a" = -R ] || { rm -f "\$DB/\$a"; rm -rf "\$PKGROOT"; } ;; esac; done ;;
    -U) mkdir -p "\$DB" "\$PKGROOT/usr/bin"; cp "\$2" "\$DB/cortland"; rm -f "\$PKGROOT/usr/bin/cortland-mcp"
        # v0.1.x packages also shipped /usr/bin/cortland-mcp.
        extra=""; grep -q ' 0\.1\.' "\$2" && extra=cortland-mcp
        for h in cortland cortlandd cortland-ctl cortland-agent-status cortland-telemetry cortland-sandbox-net \$extra; do
            printf '#!/bin/sh\\n# package %s, %s\\n' "\$h" "\$(cat "\$2")" >"\$PKGROOT/usr/bin/\$h"
        done ;;
    *) exit 1 ;;
esac
EOF
    # makepkg -si: "builds" the PKGBUILD in the current folder and installs it
    # through the fake sudo + pacman, as makepkg would.
    cat >"$T/bin/makepkg" <<EOF
#!/bin/sh
echo "makepkg \$* (in \$PWD)" >>"$T/log/makepkg.log"
[ -f PKGBUILD ] && [ -f cortland.install ] || { echo "makepkg: no PKGBUILD" >&2; exit 1; }
ver="\$(sed -n 's/^pkgver=//p' PKGBUILD)"
echo "cortland \$ver" >pkg
sudo pacman -U pkg
EOF
    printf '#!/bin/sh\nexit 0\n' >"$T/bin/git"
    printf '#!/bin/sh\nexit 0\n' >"$T/bin/gcc"
    chmod 755 "$T/bin/curl" "$T/bin/sudo" "$T/bin/pacman" "$T/bin/makepkg" "$T/bin/git" "$T/bin/gcc"
    # Off until a test turns Arch on.
    arch_off
}

arch_on() { for t in pacman makepkg git gcc; do [ -e "$T/bin/$t" ] || mv "$T/bin/.off-$t" "$T/bin/$t"; done; }
arch_off() { for t in pacman makepkg git gcc; do [ -e "$T/bin/$t" ] && mv "$T/bin/$t" "$T/bin/.off-$t"; done; return 0; }

# The sealed environment, for env -i.
world_env() {
    printf '%s\n' \
        "HOME=$H" "USER=${USER:-tester}" "LOGNAME=${USER:-tester}" "LANG=C.UTF-8" "TERM=dumb" \
        "PATH=$T/bin:$BIN" "SHELL=/bin/sh" "TMPDIR=$T" \
        "XDG_DATA_HOME=$DATA" "XDG_CONFIG_HOME=$H/.config" "XDG_STATE_HOME=$H/.local/state" \
        "XDG_CACHE_HOME=$H/.cache" "XDG_RUNTIME_DIR=$T/run" \
        "CORTLAND_SOCKET_PATH=$T/run/c.sock" "CORTLAND_DAEMON_SOCKET=$T/run/d.sock" \
        "QT_QPA_PLATFORM=offscreen" "QT_FORCE_STDERR_LOGGING=1"
}

# Runs install.sh with ARGS in the world, without a terminal. Output in $OUT,
# status in $RC.
inst() {
    local e=()
    mapfile -t e < <(world_env)
    OUT="$(cd "$H" && setsid -w env -i "${e[@]}" sh "$INSTALL_SH" "$@" 2>&1)" && RC=0 || RC=$?
    printf '%s\n' "$OUT" | sed 's/^/    | /'
    printf '    | (exit %s)\n' "$RC"
}

# Runs install.sh with a pseudo-terminal that answers ANSWER to its prompt.
inst_tty() {
    local answer="$1"; shift
    local e=() q="" a
    mapfile -t e < <(world_env)
    for a in "$@"; do q="$q '$a'"; done
    OUT="$(set -o pipefail; cd "$H" && printf '%s\n' "$answer" | env -i "${e[@]}" timeout 60 script -qec "sh '$INSTALL_SH'$q" /dev/null 2>&1 | tr -d '\r')" && RC=0 || RC=$?
    # script's own status is the command's (-e).
    printf '%s\n' "$OUT" | sed 's/^/    | /'
    printf '    | (exit %s)\n' "$RC"
}
has() { printf '%s\n' "$OUT" | grep -qF -- "$1"; }

# The pid of a process running an executable from under $1.
pid_running_from() {
    local p e
    for p in /proc/[0-9]*; do
        e="$(readlink "$p/exe" 2>/dev/null)" || continue
        case "$e" in "$1"/*) echo "${p#/proc/}"; return 0 ;; esac
    done
    return 1
}
# Gone, or a zombie nobody reaped yet.
gone() { [ ! -r "/proc/$1/stat" ] || [ "$(cut -d' ' -f3 "/proc/$1/stat" 2>/dev/null)" = Z ]; }
wait_gone() { local i=0; while ! gone "$1" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done; gone "$1"; }

# Kills whatever still runs from the world, then removes it.
cleanup_world() {
    [ -n "${T:-}" ] && [ -d "$T" ] || return 0
    local pid n=0
    while pid="$(pid_running_from "$T")" && [ $n -lt 20 ]; do kill -9 "$pid" 2>/dev/null; n=$((n + 1)); sleep 0.1; done
    if [ -n "${KEEP:-}" ]; then note "kept the world in $T"; else rm -rf "$T"; fi
}

# Settings and state Cortland keeps across install, upgrade, rollback and
# removal. Seeded with markers; checked by preserved_ok.
seed_settings() {
    mkdir -p "$H/.config/cortland" "$H/.local/state/cortland" "$ROOT/sessions"
    printf '[queue]\nenabled = true\n# marker %s\n' "$1" >"$H/.config/cortland/config.toml"
    printf 'state %s\n' "$1" >"$H/.local/state/cortland/marker"
    printf 'session %s\n' "$1" >"$ROOT/sessions/marker"
    SETTINGS_SUM="$(cat "$H/.config/cortland/config.toml" "$H/.local/state/cortland/marker" "$ROOT/sessions/marker" | sha256sum)"
}
preserved_ok() {
    [ "$(cat "$H/.config/cortland/config.toml" "$H/.local/state/cortland/marker" "$ROOT/sessions/marker" 2>/dev/null | sha256sum)" = "$SETTINGS_SUM" ]
}

# Agent hooks as Cortland writes them, in the world's HOME.
seed_hooks() {
    mkdir -p "$H/.claude" "$H/.codex" "$H/.pi/agent/extensions" "$H/.gemini/config" "$H/.grok/hooks"
    cat >"$H/.claude/settings.json" <<EOF
{"hooks":{"Stop":[{"hooks":[{"type":"command","command":"$BIN/cortland-agent-status idle"}]}]}}
EOF
    printf '[features]\nhooks = true\n# %s/cortland-agent-status\n' "$BIN" >"$H/.codex/config.toml"
    printf '// cortland-status\n' >"$H/.pi/agent/extensions/cortland-status.ts"
    printf '{"cortland":{}}\n' >"$H/.gemini/config/hooks.json"
    printf '{"hooks":{"Stop":[{"hooks":[{"type":"command","command":"%s/cortland-agent-status done grok"}]}]}}\n' "$BIN" >"$H/.grok/hooks/cortland.json"
    HOOKS_SUM="$(hooks_sum)"
}
hooks_sum() { cat "$H/.claude/settings.json" "$H/.codex/config.toml" "$H/.pi/agent/extensions/cortland-status.ts" "$H/.gemini/config/hooks.json" "$H/.grok/hooks/cortland.json" 2>/dev/null | sha256sum; }

# What a finished AppImage install must have.
installed_ok() { # build id
    local b="$1"
    [ "$(readlink "$APPS/current")" = "$b" ] &&
        [ -x "$APPS/$b/AppRun" ] &&
        grep -q 'install.sh' "$BIN/cortland" &&
        grep -qx "exec \"$APPS/current/AppRun\" \"\$@\"" "$BIN/cortland" &&
        [ -f "$DESKTOP" ] && grep -qx "Exec=$BIN/cortland" "$DESKTOP" &&
        [ -s "$ICON" ]
}

# Everything AppImage uninstall must remove.
removed_ok() {
    local f
    for f in "$BIN/cortland" "$APPS" "$RT" "$DESKTOP" "$ICON"; do absent "$f" || { echo "    left: $f"; return 1; }; done
    return 0
}

helpers_absent() {
    local h
    for h in cortland-ctl cortland-agent-status cortland-telemetry; do absent "$BIN/$h" || { echo "    left: $BIN/$h"; return 1; }; done
    return 0
}

summary() {
    printf '\n=== %s passed, %s failed\n' "$PASSES" "$FAILS"
    [ "$FAILS" = 0 ]
}
