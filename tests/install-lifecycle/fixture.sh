#!/usr/bin/env bash
# Install lifecycle, fixture tier: runs the repository's install.sh through
# fresh install, repeat install, upgrade, pinned rollback, failed downloads
# and checksums, and uninstall, on Linux AppImage and (simulated) Arch paths.
#
#   tests/install-lifecycle/fixture.sh [--keep]
#
# No network, no root, no containers, a few seconds. Nothing outside one
# temporary folder is written: see lib.sh for the sealed world and its guards.
#
# What is real and what is simulated:
# - REAL: install.sh itself, unmodified, and every file it writes; its /proc
#   scans for running builds and daemons (against stand-in processes that
#   are real processes running from the install's folders).
# - FIXTURE: the AppImages. Each is a small shell script that unpacks a tree
#   with the real layout (AppRun, usr/bin/*, usr/share/cortland/portable,
#   the desktop file and icon), served by a fake curl at the GitHub URLs
#   install.sh asks for.
# - SIMULATED: what the app does when it starts (portableruntime::stage and
#   AgentInstaller::installHelpers: the runtime folder, its `current` link,
#   helper copies in ~/.local/bin), done by simulate_start below; a running
#   window or daemon is a copy of sleep(1) under the right name and folder;
#   Arch's makepkg, pacman and sudo are fakes that record what they're asked.
#   real.sh runs the real app and daemon from real release AppImages.
#
# Exit status 0 when every check passes. Known production defects are
# printed as "DEFECT:" lines and don't fail the run (pass --strict to make
# them fail).

HERE="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
. "$HERE/lib.sh"

STRICT=""
for a in "$@"; do
    case "$a" in
        --keep) KEEP=1 ;;
        --strict) STRICT=1 ;;
        -h|--help) sed -n '2,28p' "$0"; exit 0 ;;
        *) echo "unknown option $a" >&2; exit 2 ;;
    esac
done
DEFECTS=0
defect() { DEFECTS=$((DEFECTS + 1)); printf 'DEFECT: %s\n' "$*"; [ -z "$STRICT" ] || FAILS=$((FAILS + 1)); }

OLD=0.9.0
NEW=1.0.0
OLD_BUILD="$OLD-aaaaaaaaaaaa-111111111111"
NEW_BUILD="$NEW-bbbbbbbbbbbb-222222222222"
SLEEP="$(PATH=/usr/bin:/bin command -v sleep)"

# A fixture AppImage at releases/vVERSION/ (and, with a third argument,
# with that flaw: nomarker, badsum, nosum, mcp).
make_appimage() { # version build [flaw]
    local v="$1" b="$2" flaw="${3:-}"
    local tree="$T/fx/$b${flaw:+-$flaw}/squashfs-root" dir="$T/net/releases/v$v${flaw:+-$flaw}"
    local name="Cortland-$v-x86_64.AppImage" h
    mkdir -p "$tree/usr/bin" "$tree/usr/share/cortland" "$tree/usr/share/applications" \
        "$tree/usr/share/icons/hicolor/512x512/apps" "$dir"
    printf '#!/bin/sh\nHERE="$(dirname "$(readlink -f "$0")")"\nexec "$HERE/usr/bin/cortland" "$@"\n' >"$tree/AppRun"
    printf '#!/bin/sh\n# fixture cortland %s\n[ "$1" = --version ] && { echo "cortland %s"; exit 0; }\necho "cortland %s $*"\n' \
        "$b" "$v" "$b" >"$tree/usr/bin/cortland"
    for h in cortlandd cortland-ctl cortland-agent-status cortland-telemetry cortland-sandbox-net ${flaw:+$([ "$flaw" = mcp ] && echo cortland-mcp)}; do
        printf '#!/bin/sh\n# fixture %s %s\necho "%s %s"\n' "$h" "$b" "$h" "$b" >"$tree/usr/bin/$h"
    done
    chmod 755 "$tree/AppRun" "$tree"/usr/bin/*
    [ "$flaw" = nomarker ] || printf '%s\n' "$b" >"$tree/usr/share/cortland/portable"
    printf '[Desktop Entry]\nType=Application\nName=Cortland\nExec=cortland\nIcon=cortland\n' \
        >"$tree/usr/share/applications/cortland.desktop"
    printf 'PNG %s\n' "$b" >"$tree/usr/share/icons/hicolor/512x512/apps/cortland.png"
    cat >"$dir/$name" <<EOF
#!/bin/sh
# Fixture AppImage for Cortland $b: unpacks like --appimage-extract.
case "\$1" in
    --appimage-extract) cp -a '$tree' squashfs-root ;;
    *) exec '$tree/AppRun' "\$@" ;;
esac
EOF
    chmod 755 "$dir/$name"
    case "$flaw" in
        nosum) ;;
        badsum) printf '%064d  %s\n' 0 "$name" >"$dir/$name.sha256" ;;
        *) (cd "$dir" && sha256sum "$name" >"$name.sha256") ;;
    esac
}

# SIMULATED app start: stages ~/.local/share/cortland/runtime/<build>/ from
# the installed tree, points runtime/current at it, prunes unused runtime
# folders and copies the helpers into ~/.local/bin (over links, as rename
# does), like portableruntime::stage and AgentInstaller::installHelpers.
simulate_start() { # build [extra helpers...]
    local b="$1" f d e used; shift
    mkdir -p "$RT/$b" "$BIN"
    for f in cortlandd cortland-agent-status cortland-telemetry cortland-ctl cortland-sandbox-net; do cp "$APPS/$b/usr/bin/$f" "$RT/$b/$f"; done
    printf '%s\n' "$b" >"$RT/$b/.complete"
    ln -sfn "$b" "$RT/current"
    for d in "$RT"/*; do
        [ -d "$d" ] && [ ! -L "$d" ] && [ "${d##*/}" != "$b" ] || continue
        pid_running_from "$d" >/dev/null || rm -rf "$d"
    done
    for f in cortland-agent-status cortland-telemetry cortland-ctl "$@"; do
        e="$RT/$b/$f"; [ -f "$e" ] || e="$APPS/$b/usr/bin/$f"
        cmp -s "$e" "$BIN/$f" 2>/dev/null && continue
        cp "$e" "$BIN/$f.cortland-new" && chmod 755 "$BIN/$f.cortland-new" && mv -f "$BIN/$f.cortland-new" "$BIN/$f"
    done
}

# A process named NAME running from DIR (a copy of sleep), like a window or
# daemon still running from an old build. Prints its pid.
start_stand_in() { # dir name
    mkdir -p "$1"
    cp "$SLEEP" "$1/$2"
    "$1/$2" 300 >/dev/null 2>&1 &
    echo $!
}

trap cleanup_world EXIT
trap 'exit 130' INT TERM
make_world
make_appimage "$OLD" "$OLD_BUILD"
make_appimage "$NEW" "$NEW_BUILD"
make_appimage "$NEW" "$NEW_BUILD" badsum
make_appimage "$NEW" "$NEW_BUILD" nosum
make_appimage "$NEW" "$NEW_BUILD" nomarker
printf 'v%s\n' "$NEW" >"$T/net/latest"
echo "world: $T (HOME=$H)"

# ------------------------------------------------------------------ guards
section "Guards"
check "no real sudo, pacman, makepkg or curl on the world's PATH" \
    sh -c "! PATH='$T/bin' command -v pacman >/dev/null && [ \"\$(readlink -f '$T/bin/sudo')\" = '$T/bin/sudo' ] && [ \"\$(readlink -f '$T/bin/curl')\" = '$T/bin/curl' ]"
check "HOME, XDG_RUNTIME_DIR and both sockets are inside the world" \
    sh -c "! printf '%s\\n' \"\$0\" | grep -E '^(HOME|XDG_[A-Z_]+|CORTLAND_SOCKET_PATH|CORTLAND_DAEMON_SOCKET)=' | grep -v '=$T/'" "$(world_env)"
world_env | grep -E '^(HOME|XDG_RUNTIME_DIR|CORTLAND_SOCKET_PATH|CORTLAND_DAEMON_SOCKET)=' | sed 's/^/    /'

# ----------------------------------------------------- fresh install, pinned
section "Fresh install of v$OLD (pinned with --version)"
seed_settings fresh
inst --version "v$OLD"
check "exits 0" [ "$RC" = 0 ]
check "SHA-256 checked" has "SHA-256 ok"
check "app/current -> $OLD_BUILD, launcher, desktop entry (Exec rewritten) and icon" installed_ok "$OLD_BUILD"
check "launcher runs the installed build" sh -c "'$BIN/cortland' --version | grep -qx 'cortland $OLD'"
for h in cortland-ctl cortland-agent-status cortland-telemetry; do
    check "helper $h is a link to app/current/usr/bin/$h (until first start)" \
        [ "$(readlink "$BIN/$h")" = "$APPS/current/usr/bin/$h" ]
done
check "settings, state and sessions untouched" preserved_ok
check "no temporary .install-* folder left" sh -c "! ls -d '$ROOT'/.install-* 2>/dev/null"
check "asked only for the pinned release (no /releases/latest)" sh -c "! grep -q releases/latest '$T/log/curl.log' && grep -q 'download/v$OLD/' '$T/log/curl.log'"
check "PATH hint absent ($BIN is on the world's PATH)" has "or run: cortland"

# ----------------------------------------------------------- repeat install
section "Repeat install of v$OLD"
ino_before="$(stat -c %i "$APPS/$OLD_BUILD")"
inst --version "v$OLD"
check "exits 0 and says the build is already installed" sh -c "[ $RC = 0 ] && printf '%s' \"\$0\" | grep -q 'already installed'" "$OUT"
check "same build folder kept (not re-unpacked)" [ "$(stat -c %i "$APPS/$OLD_BUILD")" = "$ino_before" ]
check "still installed" installed_ok "$OLD_BUILD"
check "settings untouched" preserved_ok

# ------------------------------------------------- first start (simulated)
section "First start of v$OLD (SIMULATED: runtime staging and helper copies)"
simulate_start "$OLD_BUILD"
check "runtime staged: runtime/current -> $OLD_BUILD with .complete" sh -c "[ \"\$(readlink '$RT/current')\" = '$OLD_BUILD' ] && [ -f '$RT/$OLD_BUILD/.complete' ]"
for h in cortland-ctl cortland-agent-status cortland-telemetry; do
    # installHelpers skips a helper whose content already matches, so the
    # links install.sh made survive the first start.
    check "helper $h stays a link into app/current (same content, so the app leaves it)" \
        sh -c "[ -L '$BIN/$h' ] && cmp -s '$BIN/$h' '$RT/current/$h'"
done

# -------------------------------------------- upgrade while a window runs
section "Upgrade to the latest release (v$NEW) while v$OLD still runs"
win_pid="$(start_stand_in "$APPS/$OLD_BUILD/usr/libexec" cortland)"
dmn_pid="$(start_stand_in "$RT/$OLD_BUILD" cortlandd-stand-in)"
note "stand-ins: window pid $win_pid (comm cortland) from $APPS/$OLD_BUILD, daemon pid $dmn_pid from $RT/$OLD_BUILD"
inst
check "exits 0" [ "$RC" = 0 ]
check "resolved the latest release through /releases/latest" grep -q releases/latest "$T/log/curl.log"
check "app/current -> $NEW_BUILD" installed_ok "$NEW_BUILD"
check "old build kept while something runs from it" sh -c "[ -d '$APPS/$OLD_BUILD' ]"
check "says it kept the running build" has "keeping $OLD_BUILD (still running)"
check "tells the person to quit and reopen" has "Cortland is running: quit and reopen it"
check "running window untouched" sh -c "! [ -r /proc/$win_pid/stat ] && exit 1; [ \"\$(cut -d' ' -f3 /proc/$win_pid/stat)\" != Z ]"
check "running daemon untouched" sh -c "[ -r /proc/$dmn_pid/stat ] && [ \"\$(cut -d' ' -f3 /proc/$dmn_pid/stat)\" != Z ]"
check "launcher runs the new build" sh -c "'$BIN/cortland' --version | grep -qx 'cortland $NEW'"
check "helpers in ~/.local/bin follow app/current to v$NEW at once (they're links)" \
    grep -q "$NEW_BUILD" "$BIN/cortland-ctl"
check "runtime/current stays v$OLD's until v$NEW starts (the running daemon's)" \
    [ "$(readlink "$RT/current")" = "$OLD_BUILD" ]
check "settings untouched" preserved_ok
kill "$win_pid" "$dmn_pid" 2>/dev/null; wait_gone "$win_pid"; wait_gone "$dmn_pid"

section "Restart on v$NEW (SIMULATED), then install again"
simulate_start "$NEW_BUILD"
check "runtime/current -> $NEW_BUILD, old runtime pruned" sh -c "[ \"\$(readlink '$RT/current')\" = '$NEW_BUILD' ] && [ ! -e '$RT/$OLD_BUILD' ]"
check "helpers now v$NEW's" grep -q "$NEW_BUILD" "$BIN/cortland-ctl"
inst
check "the old build folder, no longer running, is pruned" sh -c "[ ! -e '$APPS/$OLD_BUILD' ]"
check "still on $NEW_BUILD" installed_ok "$NEW_BUILD"

# ------------------------------------------------------ pinned rollback
section "Pinned rollback to v$OLD"
inst --version "v$OLD"
check "exits 0" [ "$RC" = 0 ]
check "app/current -> $OLD_BUILD" installed_ok "$OLD_BUILD"
check "the newer build folder is pruned (nothing runs from it)" sh -c "[ ! -e '$APPS/$NEW_BUILD' ]"
check "launcher runs v$OLD" sh -c "'$BIN/cortland' --version | grep -qx 'cortland $OLD'"
check "helpers follow app/current back to v$OLD; runtime/current stays v$NEW's until v$OLD starts" \
    sh -c "grep -q '$OLD_BUILD' '$BIN/cortland-ctl' && [ \"\$(readlink '$RT/current')\" = '$NEW_BUILD' ]"
simulate_start "$OLD_BUILD"
check "after v$OLD starts (SIMULATED): runtime and helpers are v$OLD's" sh -c "[ \"\$(readlink '$RT/current')\" = '$OLD_BUILD' ] && grep -q '$OLD_BUILD' '$BIN/cortland-ctl' && [ ! -e '$RT/$NEW_BUILD' ]"
check "settings untouched" preserved_ok

# ------------------------------------------------ failed downloads, checksums
section "Failures leave the install as it was"
snap() { ( cd "$H" && find . -path ./.cache -prune -o -print | sort; readlink "$APPS/current" ) | sha256sum; }
before="$(snap)"
expect_fail() { # description, expected text, args...
    local d="$1" t="$2"; shift 2
    inst "$@"
    if [ "$RC" != 0 ] && has "$t" && [ "$(snap)" = "$before" ]; then pass "$d"; else fail "$d"; fi
}
expect_fail "a release that doesn't exist: 'download failed', nothing changed" "download failed" --version v9.9.9
mv "$T/net/releases/v$NEW" "$T/net/releases/v$NEW.real"; mv "$T/net/releases/v$NEW-badsum" "$T/net/releases/v$NEW"
expect_fail "a checksum mismatch: refused, nothing changed" "checksum mismatch" --version "v$NEW"
mv "$T/net/releases/v$NEW" "$T/net/releases/v$NEW-badsum"; mv "$T/net/releases/v$NEW-nosum" "$T/net/releases/v$NEW"
expect_fail "a missing .sha256: refused, nothing changed" "download failed" --version "v$NEW"
mv "$T/net/releases/v$NEW" "$T/net/releases/v$NEW-nosum"; mv "$T/net/releases/v$NEW-nomarker" "$T/net/releases/v$NEW"
expect_fail "an AppImage that isn't a Cortland build: refused, nothing changed" "isn't a Cortland build" --version "v$NEW"
mv "$T/net/releases/v$NEW" "$T/net/releases/v$NEW-nomarker"; mv "$T/net/releases/v$NEW.real" "$T/net/releases/v$NEW"
mv "$T/net/latest" "$T/net/latest.off"
expect_fail "no latest release to resolve: asks for --version, nothing changed" "pass --version"
mv "$T/net/latest.off" "$T/net/latest"
expect_fail "a malformed --version: refused before any download" "wants a release tag" --version latest
check "no .install-* temporary folders left by the failures" sh -c "! ls -d '$ROOT'/.install-* 2>/dev/null"
check "still on $OLD_BUILD" installed_ok "$OLD_BUILD"

section "--url install (the path CI's smoke test uses)"
mkdir -p "$T/net/url" && cp "$T/net/releases/v$NEW"/* "$T/net/url/"
inst --url "http://fixtures.invalid/Cortland-$NEW-x86_64.AppImage"
check "--url installs $NEW_BUILD" sh -c "[ $RC = 0 ]" && check "app/current -> $NEW_BUILD" installed_ok "$NEW_BUILD"
simulate_start "$NEW_BUILD"

# ----------------------------------------------- uninstall and agent hooks
section "Uninstall with agent hooks installed, answering no"
seed_hooks
inst_tty n --uninstall
check "exits non-zero and says nothing was removed" sh -c "[ $RC != 0 ]"
check "  ...'Nothing removed.'" has "Nothing removed."
check "lists all five agents' hook files" sh -c "for a in 'Claude Code' Codex Pi Antigravity Grok; do printf '%s' \"\$0\" | grep -q \"\$a\" || exit 1; done" "$OUT"
check "points at Preferences → Agents → Remove" has "Preferences → Agents → Remove"
check "still installed" installed_ok "$NEW_BUILD"
check "hooks untouched" [ "$(hooks_sum)" = "$HOOKS_SUM" ]

section "Uninstall with hooks, a running daemon and a helper Cortland didn't write, answering yes"
# runtime/current/cortlandd replaced by a stand-in: its --stop fails, so this
# exercises install.sh's SIGTERM fallback. real.sh exercises --stop.
# Helpers as copies, not links (as when the AppImage ran, unextracted, before
# install.sh): uninstall removes copies that match runtime/current's.
for h in cortland-ctl cortland-agent-status; do rm -f "$BIN/$h"; cp "$RT/current/$h" "$BIN/$h"; done
dmn_pid="$(start_stand_in "$RT/$NEW_BUILD" cortlandd)"
rm -f "$BIN/cortland-telemetry"
printf '#!/bin/sh\n# my own telemetry wrapper\n' >"$BIN/cortland-telemetry"; chmod 755 "$BIN/cortland-telemetry"
inst_tty y --uninstall
check "exits 0" [ "$RC" = 0 ]
check "asked before removing" has "Uninstall anyway and keep the hooks? [y/N]"
check "removed launcher, app, runtime, desktop entry and icon" removed_ok
check "removed the helper copies matching runtime/current" sh -c "[ ! -e '$BIN/cortland-ctl' ] && [ ! -e '$BIN/cortland-agent-status' ]"
check "kept the helper it didn't write ($BIN/cortland-telemetry)" grep -q "my own telemetry wrapper" "$BIN/cortland-telemetry"
check "  ...and said so" has "kept $BIN/cortland-telemetry: not a copy or link Cortland made"
check "stopped the daemon running from its folders (SIGTERM fallback)" wait_gone "$dmn_pid"
check "settings, state and sessions kept" preserved_ok
check "agent hooks untouched" [ "$(hooks_sum)" = "$HOOKS_SUM" ]
check "after removal, says where hooks stay and how to clear them" has "Cortland's agent hooks stay in:"
check "never called sudo" sh -c "[ ! -s '$T/log/sudo.log' ]"
rm -f "$BIN/cortland-telemetry"

section "Uninstall with nothing installed"
inst --uninstall
check "exits 0 and says there's nothing to remove" sh -c "[ $RC = 0 ]" && check "  ...message" has "No Cortland AppImage install found"

section "Uninstall without a terminal, hooks present (no prompt possible)"
inst --version "v$NEW" >/dev/null
inst --uninstall
check "proceeds without asking (no terminal), exits 0" sh -c "[ $RC = 0 ]"
check "  ...still warns about the hooks first" has "Cortland's agent hooks are still installed in:"
check "  ...removed" removed_ok

section "Reinstall over dangling helper links left by a removed install"
for h in cortland-ctl cortland-agent-status cortland-telemetry; do ln -sfn "$H/gone/usr/bin/$h" "$BIN/$h"; done
inst --version "v$NEW"
check "dangling links replaced with links into app/current" sh -c "for h in cortland-ctl cortland-agent-status cortland-telemetry; do [ -x '$BIN/'\$h ] || exit 1; done"
inst --uninstall --yes
check "removed again" removed_ok
check "helpers removed" helpers_absent

section "Uninstall after a v0.1.x install that left cortland-mcp in ~/.local/bin"
make_appimage 0.1.5 "0.1.5-cccccccccccc-333333333333" mcp
mv "$T/net/releases/v0.1.5-mcp" "$T/net/releases/v0.1.5"
inst --version v0.1.5 >/dev/null
simulate_start "0.1.5-cccccccccccc-333333333333" cortland-mcp
check "the 0.1.5-style start put cortland-mcp in ~/.local/bin" [ -x "$BIN/cortland-mcp" ]
inst --uninstall --yes
check "uninstall removed the rest" removed_ok
check "cortland-mcp, identical to the v0.1.5 build's own copy, removed" absent "$BIN/cortland-mcp"
check "  ...and said what it removed" has "removed from $BIN: cortland-ctl cortland-agent-status cortland-telemetry cortland-mcp"
rm -f "$BIN/cortland-mcp"

section "Uninstall keeps a cortland-mcp that isn't Cortland's (a link elsewhere)"
inst --version "v$NEW" >/dev/null
printf '#!/bin/sh\n# my own mcp server\n' >"$H/my-mcp"; chmod 755 "$H/my-mcp"
ln -s "$H/my-mcp" "$BIN/cortland-mcp"
inst --uninstall --yes
check "removed the rest" sh -c "[ $RC = 0 ]" && check "  ...helpers gone" helpers_absent
check "kept the cortland-mcp link to $H/my-mcp" [ "$(readlink "$BIN/cortland-mcp")" = "$H/my-mcp" ]
check "  ...and said so" has "kept $BIN/cortland-mcp"
rm -f "$BIN/cortland-mcp" "$H/my-mcp"

section "Uninstall keeps a custom plain cortland-mcp beside helpers linked into the runtime"
# The reproduction for PR 56: a recognised helper next to it once made any
# plain cortland-mcp count as Cortland's.
inst --version "v$NEW" >/dev/null
simulate_start "$NEW_BUILD"
ln -sfn "$RT/current/cortland-ctl" "$BIN/cortland-ctl"
printf '#!/bin/sh\n# my own mcp server, plain file\n' >"$BIN/cortland-mcp"; chmod 755 "$BIN/cortland-mcp"
inst --uninstall --yes
check "exits 0" [ "$RC" = 0 ]
check "removed the cortland-ctl link into the runtime" absent "$BIN/cortland-ctl"
check "  ...and the other helpers" helpers_absent
check "kept the custom cortland-mcp, contents unchanged" grep -q "my own mcp server, plain file" "$BIN/cortland-mcp"
check "  ...said so" has "kept $BIN/cortland-mcp: no copy or link Cortland made matches it"
check "  ...and didn't claim to remove it" sh -c "! printf '%s' \"\$0\" | grep 'removed from' | grep -q cortland-mcp" "$OUT"
rm -f "$BIN/cortland-mcp"

section "Uninstall keeps a v0.1.x cortland-mcp once the build it came from is pruned"
inst --version v0.1.5 >/dev/null
simulate_start "0.1.5-cccccccccccc-333333333333" cortland-mcp
inst --version "v$NEW" >/dev/null
simulate_start "$NEW_BUILD"
check "v0.1.5's app and runtime folders are gone (pruned)" sh -c "[ ! -e '$APPS/0.1.5-cccccccccccc-333333333333' ] && [ ! -e '$RT/0.1.5-cccccccccccc-333333333333' ]"
check "  ...and its cortland-mcp is still in ~/.local/bin" [ -f "$BIN/cortland-mcp" ]
inst --uninstall --yes
check "exits 0, helpers removed" sh -c "[ $RC = 0 ]" && check "  ...helpers gone" helpers_absent
check "kept cortland-mcp: nothing left to compare it with" [ -f "$BIN/cortland-mcp" ]
check "  ...said so, naming v0.1.x" has "kept $BIN/cortland-mcp: no copy or link Cortland made matches it (v0.1.x builds installed one"
rm -f "$BIN/cortland-mcp"

# ------------------------------------------------------ Arch (simulated)
section "Arch (SIMULATED makepkg, pacman and sudo): install pinned, from the release tag's PKGBUILD"
arch_on
: >"$T/log/sudo.log"
mkdir -p "$T/net/raw/v$NEW/aur/cortland" "$T/net/raw/main/aur/cortland"
printf 'pkgname=cortland\npkgver=%s\n' "$NEW" >"$T/net/raw/v$NEW/aur/cortland/PKGBUILD"
printf 'post_install() { :; }\n' >"$T/net/raw/v$NEW/aur/cortland/cortland.install"
printf 'pkgname=cortland\npkgver=%s\n' "$NEW" >"$T/net/raw/main/aur/cortland/PKGBUILD"
printf 'post_install() { :; }\n' >"$T/net/raw/main/aur/cortland/cortland.install"
inst --version "v$NEW" --yes
check "exits 0, built with makepkg -si --noconfirm" sh -c "[ $RC = 0 ] && grep -q 'makepkg -si --needed --noconfirm' '$T/log/makepkg.log'"
check "used the tag's PKGBUILD" has "PKGBUILD from tag v$NEW"
check "installed through sudo pacman (fake)" sh -c "grep -q 'sudo pacman -U' '$T/log/sudo.log' && [ -f '$T/pacman/cortland' ]"
check "no AppImage files written" sh -c "[ ! -e '$APPS' ] && [ ! -e '$BIN/cortland' ]"

section "Arch: a pinned release older than aur/cortland falls back to main's PKGBUILD only when versions match"
inst --version v0.8.0 --yes
check "refuses when main's PKGBUILD builds another version" sh -c "[ $RC != 0 ]"
check "  ...and says which to use" has "no PKGBUILD for v0.8.0 (main's builds v$NEW)"
rm -rf "$T/net/raw/v$NEW"
inst --version "v$NEW" --yes
check "uses main's when it builds the pinned version" sh -c "[ $RC = 0 ]" && check "  ...says so" has "PKGBUILD from main (builds v$NEW)"

section "Arch: uninstall the package (hooks present, helpers copied into ~/.local/bin by Install hooks)"
seed_hooks
# As Install copies them: the package's own (the fake package keeps its
# files in $T/pkgroot), plus a same-name cortland-mcp that matches nothing
# Cortland has and one helper that isn't Cortland's.
for h in cortland-ctl cortland-agent-status; do cp "$T/pkgroot/usr/bin/$h" "$BIN/$h"; done
printf '#!/bin/sh\n# my own mcp server, beside package copies\n' >"$BIN/cortland-mcp"
printf '#!/bin/sh\n# my own telemetry wrapper\n' >"$BIN/cortland-telemetry"
chmod 755 "$BIN"/cortland-*
inst --uninstall --yes
check "exits 0, removed with sudo pacman -R --noconfirm cortland" sh -c "[ $RC = 0 ] && grep -q 'sudo pacman -R --noconfirm cortland' '$T/log/sudo.log' && [ ! -f '$T/pacman/cortland' ]"
check "warned about the hooks before and after" sh -c "printf '%s' \"\$0\" | grep -q 'still installed in:' && printf '%s' \"\$0\" | grep -q 'stay in:'" "$OUT"
check "hooks untouched" [ "$(hooks_sum)" = "$HOOKS_SUM" ]
check "Arch uninstall removed the package's helper copies in ~/.local/bin" sh -c "[ ! -e '$BIN/cortland-agent-status' ] && [ ! -e '$BIN/cortland-ctl' ]"
check "kept the cortland-mcp that matches nothing, beside the package's copies" grep -q "my own mcp server, beside package copies" "$BIN/cortland-mcp"
check "  ...and said so" has "kept $BIN/cortland-mcp: no copy or link Cortland made matches it"
check "kept the helper that isn't the package's, and said so" sh -c "grep -q 'my own telemetry wrapper' '$BIN/cortland-telemetry' && printf '%s' \"\$0\" | grep -qF 'kept $BIN/cortland-telemetry'" "$OUT"
if [ -x /usr/bin/cortlandd ]; then
    note "this host has /usr/bin/cortlandd: uninstall ran '/usr/bin/cortlandd --stop', aimed at $T/run/d.sock by CORTLAND_DAEMON_SOCKET (no daemon there)"
fi
rm -f "$BIN"/cortland-*

section "Arch: a v0.1.x package's genuine cortland-mcp copy is removed"
mkdir -p "$T/net/raw/v0.1.5/aur/cortland"
printf 'pkgname=cortland\npkgver=0.1.5\n' >"$T/net/raw/v0.1.5/aur/cortland/PKGBUILD"
printf 'post_install() { :; }\n' >"$T/net/raw/v0.1.5/aur/cortland/cortland.install"
inst --version v0.1.5 --yes >/dev/null
check "the simulated v0.1.5 package ships cortland-mcp" [ -f "$T/pkgroot/usr/bin/cortland-mcp" ]
for h in cortland-ctl cortland-agent-status cortland-telemetry cortland-mcp; do cp "$T/pkgroot/usr/bin/$h" "$BIN/$h"; done
inst --uninstall --yes
check "exits 0" [ "$RC" = 0 ]
check "removed every copy, cortland-mcp included" sh -c "for h in cortland-ctl cortland-agent-status cortland-telemetry cortland-mcp; do [ ! -e '$BIN/'\$h ] || exit 1; done"
check "  ...and said so" has "removed from $BIN: cortland-ctl cortland-agent-status cortland-telemetry cortland-mcp"

section "Arch: helpers replaced while pacman -R runs are kept (ownership rechecked)"
inst --version "v$NEW" --yes >/dev/null
for h in cortland-ctl cortland-agent-status cortland-telemetry; do cp "$T/pkgroot/usr/bin/$h" "$BIN/$h"; done
printf '#!/bin/sh\n# my own script\n' >"$H/my-script"; chmod 755 "$H/my-script"
# While pacman -R waits, the person puts their own cortland-ctl in place and
# turns cortland-agent-status into a link to their own script.
{
    echo '#!/bin/sh'
    echo "printf '#!/bin/sh\\n# my replacement cortland-ctl\\n' >'$BIN/cortland-ctl'"
    echo "rm -f '$BIN/cortland-agent-status'; ln -s '$H/my-script' '$BIN/cortland-agent-status'"
} >"$T/during-pacman-R"
chmod 755 "$T/during-pacman-R"
inst --uninstall --yes
rm -f "$T/during-pacman-R"
check "exits 0, package removed" sh -c "[ $RC = 0 ] && [ ! -f '$T/pacman/cortland' ]"
check "kept the cortland-ctl written during pacman -R" grep -q "my replacement cortland-ctl" "$BIN/cortland-ctl"
check "kept the cortland-agent-status link made during pacman -R" [ "$(readlink "$BIN/cortland-agent-status")" = "$H/my-script" ]
check "  ...said so for cortland-ctl" has "kept $BIN/cortland-ctl: it changed during the uninstall"
check "  ...and for cortland-agent-status" has "kept $BIN/cortland-agent-status: it changed during the uninstall"
check "removed the untouched copy (cortland-telemetry)" absent "$BIN/cortland-telemetry"
check "  ...and reported only that one removed" has "removed from $BIN: cortland-telemetry"
rm -f "$BIN"/cortland-* "$H/my-script"

section "Arch with an AppImage install too"
inst --version "v$NEW" --appimage >/dev/null
inst --version "v$NEW" --yes
check "notes the AppImage install and how to remove it" has "remove it with: sh install.sh --uninstall --appimage"
# Mixed: cortland-ctl a copy of the package's, cortland-agent-status the
# AppImage install's link, cortland-telemetry a copy of the AppImage build's,
# and a custom cortland-mcp beside them all.
rm -f "$BIN/cortland-ctl"; cp "$T/pkgroot/usr/bin/cortland-ctl" "$BIN/cortland-ctl"
rm -f "$BIN/cortland-telemetry"; cp "$APPS/current/usr/bin/cortland-telemetry" "$BIN/cortland-telemetry"
printf '#!/bin/sh\n# my own mcp server, mixed install\n' >"$BIN/cortland-mcp"; chmod 755 "$BIN/cortland-mcp"
check "cortland-agent-status is the AppImage install's link" [ "$(readlink "$BIN/cortland-agent-status")" = "$APPS/current/usr/bin/cortland-agent-status" ]
inst --uninstall --yes
check "uninstall removes the package and the AppImage install" sh -c "[ $RC = 0 ] && [ ! -f '$T/pacman/cortland' ]" && check "  ...AppImage files gone" removed_ok
check "  ...and every helper of either install" helpers_absent
check "kept the custom cortland-mcp" grep -q "my own mcp server, mixed install" "$BIN/cortland-mcp"
check "  ...reported once, not by both passes" [ "$(printf '%s\n' "$OUT" | grep -cF "kept $BIN/cortland-mcp")" = 1 ]
rm -f "$BIN/cortland-mcp"
arch_off

section "Nothing escaped the world"
check "fake curl never saw a URL outside the fixtures" sh -c "! grep -q BLOCKED '$T/log/curl.log'"
check "no process still runs from the world" sh -c "! (for p in /proc/[0-9]*; do case \"\$(readlink \$p/exe 2>/dev/null)\" in '$T'/*) exit 0;; esac; done; exit 1)"

printf '\n%s known defect(s) reported\n' "$DEFECTS"
summary
