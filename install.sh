#!/bin/sh
# Installs Cortland, a terminal built for AI agents.
#
#   curl -fsSL https://cortland.app/install.sh | sh
#   curl -fsSL https://cortland.app/install.sh | sh -s -- --version v0.1.2
#   curl -fsSL https://cortland.app/install.sh | sh -s -- --uninstall
#
# macOS (Apple silicon): downloads the release's Cortland.dmg from
# rodgtr1/cortland, checks its SHA-256, mounts it without opening Finder,
# checks the app's code signature (Developer ID, team 2UWZ923R8C), and copies
# Cortland.app into /Applications. No sudo. Running it again upgrades.
#
# Arch and Arch-based distros: builds the release with makepkg from the
# PKGBUILD in aur/cortland/ (makepkg asks for your password to install).
# Everything else: downloads the release's AppImage, checks its SHA-256, and
# unpacks it into ~/.local (no root, no FUSE needed). Running it again
# upgrades to the latest release.
#
# Options:
#   --version vX.Y.Z  install this release instead of the latest
#   --uninstall       remove Cortland (your settings in ~/.config/cortland stay)
#   --appimage        use the AppImage on Arch too
#   --yes             don't ask (Arch: makepkg/pacman --noconfirm; macOS:
#                     quit a running Cortland without asking)
#   --url URL         install the AppImage (macOS: the DMG) at URL (its
#                     checksum at URL.sha256)
#   -h, --help        this help
#
# CORTLAND_MAC_APPDIR (macOS, for testing): install into this folder instead
# of /Applications.
set -eu

# Everything is inside main(), called on the last line: if a curl | sh
# download is cut off, the shell sees an unfinished function and runs
# nothing. (Not indented, so the heredocs' terminators stay at column 0.)
main() {

REPO="rodgtr1/cortland-linux"
GITHUB="https://github.com/$REPO"
RAW="https://raw.githubusercontent.com/$REPO"

DATA="${XDG_DATA_HOME:-$HOME/.local/share}"
case "$DATA" in /*) ;; *) DATA="$HOME/.local/share" ;; esac
ROOT="$DATA/cortland"
APPS="$ROOT/app"
BIN="$HOME/.local/bin"
DESKTOP="$DATA/applications/cortland.desktop"
ICON="$DATA/icons/hicolor/512x512/apps/cortland.png"
HELPERS="cortland-ctl cortland-agent-status cortland-telemetry"

say() { printf '%s\n' "$*"; }
step() { printf '==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

usage() {
    cat <<'EOF'
Installs Cortland, a terminal built for AI agents.

  curl -fsSL https://cortland.app/install.sh | sh [-s -- OPTIONS]

  --version vX.Y.Z  install this release instead of the latest
  --uninstall       remove Cortland (your settings in ~/.config/cortland stay)
  --appimage        use the AppImage on Arch too
  --yes             don't ask (Arch: makepkg/pacman --noconfirm;
                    macOS: quit a running Cortland without asking)
  --url URL         install the AppImage (macOS: the DMG) at URL
                    (its checksum at URL.sha256)
  -h, --help        this help
EOF
}

version=""
action=install
force_appimage=0
noconfirm=""
url=""
while [ $# -gt 0 ]; do
    case "$1" in
        --version) [ $# -ge 2 ] || die "--version needs a value, like v0.1.2"; version="$2"; shift 2 ;;
        --version=*) version="${1#--version=}"; shift ;;
        --uninstall) action=uninstall; shift ;;
        --appimage) force_appimage=1; shift ;;
        --yes|-y) noconfirm="--noconfirm"; shift ;;
        --url) [ $# -ge 2 ] || die "--url needs a value"; url="$2"; force_appimage=1; shift 2 ;;
        --url=*) url="${1#--url=}"; force_appimage=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown option: $1 (try --help)" ;;
    esac
done
if [ -n "$version" ]; then
    case "$version" in v*) ;; *) version="v$version" ;; esac
    printf '%s' "$version" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+([.-][0-9A-Za-z.-]+)?$' ||
        die "--version wants a release tag like v0.1.2, not '$version'"
fi
is_mac=0
[ "$(uname -s)" != Darwin ] || is_mac=1
[ "$is_mac" = 0 ] || [ "$(id -u)" != 0 ] || die "run this as yourself, not root: Cortland installs into /Applications as you"
[ "$(id -u)" != 0 ] || die "run this as yourself, not root: it installs into your home folder (Arch asks for sudo itself)"
[ -n "${HOME:-}" ] && [ -d "$HOME" ] || die "HOME isn't set to a folder"

if command -v curl >/dev/null 2>&1; then
    fetch() { curl -fsSL --retry 3 -o "$2" "$1"; }
    final_url() { curl -fsSLI -o /dev/null -w '%{url_effective}' "$1"; }
elif command -v wget >/dev/null 2>&1; then
    fetch() { wget -q -O "$2" "$1"; }
    final_url() { wget -q --max-redirect=5 -S --spider "$1" 2>&1 | sed -n 's/^ *[Ll]ocation: *//p' | tail -n1 | tr -d '\r'; }
else
    die "needs curl or wget"
fi

sha256() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
    elif command -v shasum >/dev/null 2>&1; then shasum -a 256 "$1" | cut -d' ' -f1
    else die "needs sha256sum or shasum to check the download"; fi
}

# The latest release's tag, from where /releases/latest redirects.
latest_version() {
    tag="$(final_url "$GITHUB/releases/latest" || true)"
    tag="${tag##*/}"
    printf '%s' "$tag" | grep -Eq '^v[0-9]' || die "couldn't find the latest release at $GITHUB/releases (pass --version)"
    printf '%s' "$tag"
}

is_arch() { [ "$force_appimage" = 0 ] && command -v pacman >/dev/null 2>&1 && command -v makepkg >/dev/null 2>&1; }

# Interactive prompts (sudo, pacman) read the terminal, not the piped script.
tty_in() {
    if [ -r /dev/tty ] && (: </dev/tty) 2>/dev/null; then "$@" </dev/tty; else "$@"; fi
}

# Directories under $APPS some process runs an executable from.
in_use() {
    for exe in /proc/[0-9]*/exe; do
        t="$(readlink "$exe" 2>/dev/null)" || continue
        case "$t" in "$1"/*) return 0 ;; esac
    done
    return 1
}

# ---------------------------------------------------------------- Arch ---
install_arch() {
    command -v git >/dev/null 2>&1 || die "needs git: sudo pacman -S --needed git base-devel"
    command -v gcc >/dev/null 2>&1 || die "needs the build tools: sudo pacman -S --needed base-devel"
    [ -n "$version" ] || version="$(latest_version)"
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT
    step "Building Cortland $version from source with makepkg (Arch)"
    # The PKGBUILD from the release's tag; releases older than aur/cortland
    # take main's, which must be for the same version.
    if fetch "$RAW/$version/aur/cortland/PKGBUILD" "$tmp/PKGBUILD" 2>/dev/null &&
        fetch "$RAW/$version/aur/cortland/cortland.install" "$tmp/cortland.install" 2>/dev/null; then
        say "    PKGBUILD from tag $version"
    else
        fetch "$RAW/main/aur/cortland/PKGBUILD" "$tmp/PKGBUILD" || die "couldn't download the PKGBUILD"
        fetch "$RAW/main/aur/cortland/cortland.install" "$tmp/cortland.install" || die "couldn't download cortland.install"
        have="v$(sed -n 's/^pkgver=//p' "$tmp/PKGBUILD")"
        [ "$have" = "$version" ] ||
            die "no PKGBUILD for $version (main's builds $have). Use --version $have, or --appimage."
        say "    PKGBUILD from main (builds $have)"
    fi
    say "    makepkg -si: builds in $tmp, then asks sudo to install the package"
    (cd "$tmp" && tty_in makepkg -si --needed $noconfirm) || die "makepkg failed"
    if [ -d "$APPS" ]; then
        say "A Cortland AppImage install is also in $APPS; remove it with: sh install.sh --uninstall --appimage"
    fi
    step "Installed. Start Cortland from your launcher or run: cortland"
}

# Cortland's agent hooks, as Preferences → Agents shows them: one line per
# agent whose settings run Cortland's helpers. Read only.
agent_hooks_found() {
    grep -qs 'cortland-agent-status' "$HOME/.claude/settings.json" && say "    Claude Code: ~/.claude/settings.json"
    grep -qs 'cortland-agent-status' "$HOME/.codex/config.toml" && say "    Codex: ~/.codex/config.toml"
    [ -f "$HOME/.pi/agent/extensions/cortland-status.ts" ] && say "    Pi: ~/.pi/agent/extensions/cortland-status.ts"
    grep -qs '"cortland"' "$HOME/.gemini/config/hooks.json" && say "    Antigravity (Gemini): ~/.gemini/config/hooks.json"
    grep -qs 'cortland-agent-status' "$HOME/.grok/hooks/cortland.json" && say "    Grok: ~/.grok/hooks/cortland.json"
    return 0
}

# Said before anything is removed, so there's still a Cortland to remove the
# hooks with. They're the agents' settings, not Cortland's files, so this
# script never edits them.
agent_hooks_note() {
    found="$(agent_hooks_found)"
    [ -n "$found" ] || return 0
    say "Cortland's agent hooks are still installed in:"
    say "$found"
    say "Uninstalling leaves them in place, running helpers that will be gone. To remove them first,"
    say "open Cortland: Preferences → Agents → Remove (it shows what changes before it does anything)."
    if [ -z "$noconfirm" ] && [ -r /dev/tty ] && (: </dev/tty) 2>/dev/null; then
        printf 'Uninstall anyway and keep the hooks? [y/N] '
        read -r answer </dev/tty || answer=""
        case "$answer" in
            y|Y|yes|YES) ;;
            *) say "Nothing removed."; exit 1 ;;
        esac
    fi
}

uninstall_arch() {
    if pacman -Qq cortland >/dev/null 2>&1; then
        # Preferences → Agents → Install (and the hook refresh at every
        # start) copies the package's helpers into ~/.local/bin. Decide which
        # are those copies now, while the package's own are there to compare.
        PKG_FILES="$(pacman -Qlq cortland 2>/dev/null || true)"
        sort_helpers
        step "Removing the cortland package (sudo pacman -R cortland)"
        stop_daemon /usr/bin/cortlandd
        tty_in sudo pacman -R $noconfirm cortland
        PKG_FILES=""
        if pacman -Qq cortland >/dev/null 2>&1; then
            say "The cortland package is still installed; helpers in $BIN left as they are."
            return 0
        fi
        # With an AppImage install too, uninstall_appimage reports what stays.
        if [ -d "$APPS" ]; then remove_helpers quiet; else remove_helpers; fi
    else
        say "The cortland package isn't installed."
    fi
}

# ------------------------------------------------------------ AppImage ---
install_appimage() {
    case "$(uname -m)" in
        x86_64|amd64) arch=x86_64 ;;
        *) die "no AppImage for $(uname -m) yet; build from source: $GITHUB#building" ;;
    esac
    if [ -z "$url" ]; then
        [ -n "$version" ] || version="$(latest_version)"
        url="$GITHUB/releases/download/$version/Cortland-${version#v}-$arch.AppImage"
    fi
    mkdir -p "$ROOT"
    # Unpacked under ~/.local/share, not /tmp: /tmp may be noexec, and the
    # final move stays on one filesystem.
    tmp="$(mktemp -d "$ROOT/.install-XXXXXX")"
    trap 'rm -rf "$tmp"' EXIT
    step "Downloading $url"
    fetch "$url" "$tmp/Cortland.AppImage" || die "download failed: $url"
    fetch "$url.sha256" "$tmp/sum" || die "download failed: $url.sha256"
    want="$(cut -d' ' -f1 "$tmp/sum" | head -n1)"
    have="$(sha256 "$tmp/Cortland.AppImage")"
    [ -n "$want" ] && [ "$want" = "$have" ] || die "checksum mismatch: expected $want, got $have"
    say "    SHA-256 ok ($have)"

    step "Unpacking into $APPS"
    chmod +x "$tmp/Cortland.AppImage"
    (cd "$tmp" && ./Cortland.AppImage --appimage-extract >/dev/null) || die "couldn't unpack the AppImage"
    build="$(head -n1 "$tmp/squashfs-root/usr/share/cortland/portable" 2>/dev/null || true)"
    printf '%s' "$build" | grep -Eq '^[0-9A-Za-z.+_-]+$' || die "this AppImage isn't a Cortland build"
    mkdir -p "$APPS"
    if [ -x "$APPS/$build/AppRun" ]; then
        say "    build $build is already installed"
    else
        rm -rf "${APPS:?}/$build"
        mv "$tmp/squashfs-root" "$APPS/$build"
    fi
    ln -sfn "$build" "$APPS/current"

    step "Adding the cortland command, launcher entry and icon"
    mkdir -p "$BIN" "$(dirname "$DESKTOP")" "$(dirname "$ICON")"
    cat >"$BIN/cortland.new" <<EOF
#!/bin/sh
# Installed by Cortland's install.sh; remove with install.sh --uninstall.
exec "$APPS/current/AppRun" "\$@"
EOF
    chmod 755 "$BIN/cortland.new"
    mv -f "$BIN/cortland.new" "$BIN/cortland"
    cp "$APPS/current/usr/share/icons/hicolor/512x512/apps/cortland.png" "$ICON"
    sed "s|^Exec=cortland|Exec=$BIN/cortland|" "$APPS/current/usr/share/applications/cortland.desktop" >"$DESKTOP"
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$(dirname "$DESKTOP")" 2>/dev/null || true
    # cortland-ctl and the hook helpers: Cortland itself copies them here on
    # every start; until the first start, point at this build's.
    for h in $HELPERS; do
        # -f: a dangling link, left by a removed install, is replaced.
        [ -e "$BIN/$h" ] || ln -sf "$APPS/current/usr/bin/$h" "$BIN/$h"
    done

    # Older builds nothing runs from any more.
    for d in "$APPS"/*; do
        [ -d "$d" ] && [ ! -L "$d" ] || continue
        [ "${d##*/}" = "$build" ] && continue
        if in_use "$d"; then say "    keeping ${d##*/} (still running)"; else rm -rf "$d"; fi
    done

    step "Installed Cortland ($build)"
    if pgrep -x cortland >/dev/null 2>&1; then
        say "Cortland is running: quit and reopen it to use this version. Your panes carry over."
    fi
    case ":$PATH:" in
        *":$BIN:"*) say "Start it from your launcher, or run: cortland" ;;
        *) say "Start it from your launcher, or run: $BIN/cortland"
           say "($BIN isn't on your PATH; add it: echo 'export PATH=\"\$HOME/.local/bin:\$PATH\"' >> ~/.profile)" ;;
    esac
}

# Stops cortlandd (and every pane it holds) with its own --stop, then any
# other cortlandd still running from Cortland's folders (one on a custom
# socket) with SIGTERM.
stop_daemon() {
    for d in "$@"; do
        [ -x "$d" ] || continue
        say "    stopping cortlandd if it runs (closes any open panes)"
        "$d" --stop >/dev/null 2>&1 || true
        break
    done
    for exe in /proc/[0-9]*/exe; do
        t="$(readlink "$exe" 2>/dev/null)" || continue
        case "$t" in
            "$ROOT"/*/cortlandd|"$ROOT"/*/cortlandd" (deleted)")
                pid="${exe#/proc/}"
                kill "${pid%/exe}" 2>/dev/null || true ;;
        esac
    done
}

# --------------------------------------------- helpers in ~/.local/bin ---
# The app copies its helpers into ~/.local/bin at every start (install.sh
# links them until then). v0.1.x builds also put cortland-mcp there, which
# no release ships any more. Uninstall removes only the ones Cortland wrote,
# each judged on its own: being next to Cortland's helpers proves nothing.
OLD_HELPERS="cortland-mcp"
PKG_FILES=""
HELPERS_OURS=""
HELPERS_KEPT=""
HELPERS_PRINTS=""

# True if ~/.local/bin/$1 is Cortland's: a link into its folders, or a file
# byte-identical to a copy in them, or (Arch) to the package's, listed in
# PKG_FILES by uninstall_arch before pacman -R.
cortland_wrote() { # helper name
    _f="$BIN/$1"
    if [ -L "$_f" ]; then
        case "$(readlink "$_f")" in "$ROOT"/*) return 0 ;; esac
        return 1
    fi
    [ -f "$_f" ] || return 1
    for _r in "$ROOT"/runtime/*/"$1" "$APPS"/*/usr/bin/"$1"; do
        [ -f "$_r" ] && cmp -s "$_f" "$_r" && return 0
    done
    _r="$(printf '%s\n' "$PKG_FILES" | grep -x ".*/bin/$1" | head -n1)"
    [ -n "$_r" ] && [ -f "$_r" ] && cmp -s "$_f" "$_r"
}

# What ~/.local/bin/$1 is now: a link's target, or a file's checksum. Taken
# when it's judged Cortland's and again just before it's removed, so one
# replaced in between (say while pacman -R waits for an answer) stays.
helper_print() { # helper name
    _f="$BIN/$1"
    if [ -L "$_f" ]; then printf 'link %s' "$(readlink "$_f")"
    elif [ -f "$_f" ]; then
        if command -v sha256sum >/dev/null 2>&1; then printf 'file %s' "$(sha256sum <"$_f" | cut -d' ' -f1)"
        elif command -v shasum >/dev/null 2>&1; then printf 'file %s' "$(shasum -a 256 <"$_f" | cut -d' ' -f1)"
        else printf 'file %s' "$(cksum <"$_f")"; fi
    else printf 'gone'; fi
}

# Splits the helpers present in ~/.local/bin into HELPERS_OURS and
# HELPERS_KEPT, and notes what each of HELPERS_OURS was.
sort_helpers() {
    HELPERS_OURS=""; HELPERS_KEPT=""; HELPERS_PRINTS=""
    for h in $HELPERS $OLD_HELPERS; do
        [ -e "$BIN/$h" ] || [ -L "$BIN/$h" ] || continue
        if cortland_wrote "$h"; then
            HELPERS_OURS="$HELPERS_OURS $h"
            HELPERS_PRINTS="$HELPERS_PRINTS
$h $(helper_print "$h")"
        else
            HELPERS_KEPT="$HELPERS_KEPT $h"
        fi
    done
}

# Removes those of HELPERS_OURS that are still what sort_helpers saw; says
# which stay (unless "quiet": another pass will).
remove_helpers() {
    _gone=""; _changed=""
    for h in $HELPERS_OURS; do
        if [ "$(printf '%s\n' "$HELPERS_PRINTS" | grep "^$h " | head -n1)" = "$h $(helper_print "$h")" ]; then
            rm -f "$BIN/$h"; _gone="$_gone $h"
        else
            _changed="$_changed $h"
        fi
    done
    [ -n "$_gone" ] && say "    removed from $BIN:$_gone"
    [ "${1:-}" = quiet ] && return 0
    for h in $_changed; do
        [ -e "$BIN/$h" ] || [ -L "$BIN/$h" ] || continue
        say "    kept $BIN/$h: it changed during the uninstall, so it may not be Cortland's any more (delete it yourself if you don't use it)"
    done
    for h in $HELPERS_KEPT; do
        if [ "$h" = cortland-mcp ]; then
            say "    kept $BIN/$h: no copy or link Cortland made matches it (v0.1.x builds installed one; delete it yourself if it's that and you don't use it)"
        else
            say "    kept $BIN/$h: not a copy or link Cortland made (delete it yourself if you don't use it)"
        fi
    done
    return 0
}

uninstall_appimage() {
    if [ ! -d "$APPS" ] && [ ! -e "$BIN/cortland" ]; then
        say "No Cortland AppImage install found in $ROOT."
        return 0
    fi
    step "Removing Cortland from $ROOT, $BIN, the launcher and icons"
    stop_daemon "$ROOT/runtime/current/cortlandd" "$APPS/current/usr/bin/cortlandd"
    if grep -q "install.sh" "$BIN/cortland" 2>/dev/null; then rm -f "$BIN/cortland"; fi
    # Before the folders go: they're what the helpers are compared with.
    sort_helpers
    remove_helpers
    rm -rf "$APPS" "$ROOT/runtime"
    rm -f "$DESKTOP" "$ICON"
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$(dirname "$DESKTOP")" 2>/dev/null || true
    step "Removed. Settings and sessions stay in ~/.config/cortland and $ROOT."
    agent_hooks_left
}

# After removal: what stayed in the agents' settings, and how to clear it by
# hand now that there's no Preferences to do it from.
agent_hooks_left() {
    found="$(agent_hooks_found)"
    [ -n "$found" ] || return 0
    say "Cortland's agent hooks stay in:"
    say "$found"
    say "Delete the entries that run cortland-agent-status or cortland-telemetry (Antigravity: the \"cortland\""
    say "hook set; Pi and Grok: that file), or reinstall Cortland and use Preferences → Agents → Remove."
}

# --------------------------------------------------------------- macOS ---
MAC_REPO="rodgtr1/cortland"
MAC_BUNDLE_ID="app.cortland.terminal"
MAC_TEAM="2UWZ923R8C"
MAC_APPDIR="${CORTLAND_MAC_APPDIR:-/Applications}"
MAC_APP="$MAC_APPDIR/Cortland.app"
CTL_LINK="$BIN/cortland-ctl"

mac_checks() {
    [ "$force_appimage" = 0 ] || [ -n "$url" ] || die "--appimage is for Linux"
    # uname -m says x86_64 under Rosetta too; ask the hardware.
    [ "$(sysctl -n hw.optional.arm64 2>/dev/null || true)" = 1 ] ||
        die "Cortland for Mac needs Apple silicon (M1 or later); there's no Intel build yet"
    major="$(sw_vers -productVersion | cut -d. -f1)"
    [ "$major" -ge 13 ] 2>/dev/null || die "Cortland needs macOS 13 or later (this is $(sw_vers -productVersion))"
    # A Homebrew install is brew's to upgrade and remove.
    if command -v brew >/dev/null 2>&1 && [ -d "$(brew --prefix)/Caskroom/cortland" ]; then
        if [ "$action" = uninstall ]; then
            die "Cortland was installed with Homebrew; remove it with: brew uninstall --cask cortland"
        fi
        die "Cortland was installed with Homebrew; upgrade it with: brew upgrade --cask cortland"
    fi
}

# Whether $1 is a Cortland.app signed by our Developer ID team.
mac_check_app() {
    [ "$(plutil -extract CFBundleIdentifier raw "$1/Contents/Info.plist" 2>/dev/null)" = "$MAC_BUNDLE_ID" ] ||
        die "$1 isn't Cortland (bundle id isn't $MAC_BUNDLE_ID)"
    codesign --verify --deep --strict "$1" 2>/dev/null || die "$1 failed its code signature check"
    team="$(codesign -dv "$1" 2>&1 | sed -n 's/^TeamIdentifier=//p')"
    [ "$team" = "$MAC_TEAM" ] || die "$1 is signed by team '$team', not Cortland's ($MAC_TEAM)"
}

# The pid of a Cortland running from $MAC_APP, if any.
mac_running_pid() {
    ps -axo pid=,comm= | awk -v exe="$MAC_APP/Contents/MacOS/Cortland" '{ pid = $1; sub(/^ *[0-9]+ +/, "") } $0 == exe { print pid; exit }'
}

# Quits a running Cortland, asking first. From 0.12.0, which ships cortlandd,
# agents keep running; before that, quitting ends them.
mac_quit() {
    pid="$(mac_running_pid)"
    [ -n "$pid" ] || return 0
    if [ -z "$noconfirm" ]; then
        (: </dev/tty) 2>/dev/null || die "Cortland is running; quit it first (or pass --yes to quit it)"
        if [ -x "$MAC_APP/Contents/MacOS/cortlandd" ]; then
            effect="Quitting it closes idle shells; agents keep running unless you turned that off."
        else
            effect="Quitting it closes every pane and the agents in them."
        fi
        printf 'Cortland is running. %s Quit now? [y/N] ' "$effect" >/dev/tty
        read -r answer </dev/tty || answer=""
        case "$answer" in y|Y|yes|YES) ;; *) die "quit Cortland, then run this again" ;; esac
    fi
    step "Quitting Cortland"
    osascript -e "tell application id \"$MAC_BUNDLE_ID\" to quit" >/dev/null 2>&1 || true
    # Cortland may ask to confirm closing running agents; give that time.
    i=0
    while kill -0 "$pid" 2>/dev/null; do
        i=$((i + 1))
        [ "$i" -le 60 ] || die "Cortland is still running; quit it, then run this again"
        sleep 1
    done
}

install_mac() {
    if [ -z "$url" ]; then
        [ -n "$version" ] || version="$(GITHUB="https://github.com/$MAC_REPO" latest_version)"
        url="https://github.com/$MAC_REPO/releases/download/$version/Cortland.dmg"
    fi
    [ -d "$MAC_APPDIR" ] || die "$MAC_APPDIR doesn't exist"
    [ -w "$MAC_APPDIR" ] ||
        die "can't write to $MAC_APPDIR (an admin account can); or open the DMG and drag Cortland into Applications: $url"
    tmp="$(mktemp -d "${TMPDIR:-/tmp}/cortland-install.XXXXXX")"
    stage=""
    mnt="$tmp/mnt"
    trap 'hdiutil detach -quiet "$mnt" >/dev/null 2>&1 || true; rm -rf "$tmp"; [ -z "$stage" ] || rm -rf "$stage"' EXIT
    step "Downloading $url"
    fetch "$url" "$tmp/Cortland.dmg" || die "download failed: $url"
    fetch "$url.sha256" "$tmp/sum" || die "download failed: $url.sha256"
    want="$(cut -d' ' -f1 "$tmp/sum" | head -n1)"
    have="$(sha256 "$tmp/Cortland.dmg")"
    [ -n "$want" ] && [ "$want" = "$have" ] || die "checksum mismatch: expected $want, got $have"
    say "    SHA-256 ok ($have)"

    step "Checking the DMG and the app's signatures"
    codesign --verify "$tmp/Cortland.dmg" 2>/dev/null || die "the DMG failed its code signature check"
    team="$(codesign -dv "$tmp/Cortland.dmg" 2>&1 | sed -n 's/^TeamIdentifier=//p')"
    [ "$team" = "$MAC_TEAM" ] || die "the DMG is signed by team '$team', not Cortland's ($MAC_TEAM)"
    mkdir "$mnt"
    hdiutil attach -quiet -nobrowse -noautoopen -readonly -mountpoint "$mnt" "$tmp/Cortland.dmg" ||
        die "couldn't mount the DMG"
    [ -d "$mnt/Cortland.app" ] || die "the DMG has no Cortland.app"
    # Copied next to the destination first, so the swap below is a rename.
    stage="$(mktemp -d "$MAC_APPDIR/.cortland-install.XXXXXX")"
    ditto "$mnt/Cortland.app" "$stage/Cortland.app" || die "couldn't copy Cortland.app into $MAC_APPDIR"
    hdiutil detach -quiet "$mnt" || true
    mac_check_app "$stage/Cortland.app"
    new="$(plutil -extract CFBundleShortVersionString raw "$stage/Cortland.app/Contents/Info.plist")"
    say "    signed by Developer ID team $MAC_TEAM, version $new"

    if [ -e "$MAC_APP" ]; then
        [ "$(plutil -extract CFBundleIdentifier raw "$MAC_APP/Contents/Info.plist" 2>/dev/null)" = "$MAC_BUNDLE_ID" ] ||
            die "$MAC_APP is there but isn't Cortland; move it away first"
        old="$(plutil -extract CFBundleShortVersionString raw "$MAC_APP/Contents/Info.plist" 2>/dev/null || echo '?')"
        mac_quit
        step "Replacing Cortland $old in $MAC_APPDIR"
        mv "$MAC_APP" "$stage/Cortland.app.old" || die "couldn't move the old $MAC_APP aside"
    else
        step "Copying Cortland.app into $MAC_APPDIR"
    fi
    mv "$stage/Cortland.app" "$MAC_APP" || die "couldn't move Cortland.app into $MAC_APPDIR"

    # cortland-ctl on the PATH, unless one already is (the source install
    # links it into /usr/local/bin).
    if ! command -v cortland-ctl >/dev/null 2>&1 && [ ! -e "$CTL_LINK" ]; then
        mkdir -p "$BIN"
        # -f: a dangling link, left by a removed install, is replaced.
        ln -sf "$MAC_APP/Contents/MacOS/cortland-ctl" "$CTL_LINK"
        say "    linked $CTL_LINK"
        case ":$PATH:" in
            *":$BIN:"*) ;;
            *) say "    ($BIN isn't on your PATH; add it: echo 'export PATH=\"\$HOME/.local/bin:\$PATH\"' >> ~/.zprofile)" ;;
        esac
    fi

    step "Installed Cortland $new in $MAC_APPDIR"
    say "Open it from Launchpad or Spotlight, or run: open -a Cortland"
}

uninstall_mac() {
    if [ ! -e "$MAC_APP" ]; then
        say "No Cortland in $MAC_APPDIR."
    else
        [ "$(plutil -extract CFBundleIdentifier raw "$MAC_APP/Contents/Info.plist" 2>/dev/null)" = "$MAC_BUNDLE_ID" ] ||
            die "$MAC_APP isn't Cortland (bundle id isn't $MAC_BUNDLE_ID); not removing it"
        mac_quit
        step "Removing $MAC_APP"
        rm -rf "$MAC_APP" || die "couldn't remove $MAC_APP"
    fi
    # Only the link this script made.
    if [ -L "$CTL_LINK" ] && [ "$(readlink "$CTL_LINK")" = "$MAC_APP/Contents/MacOS/cortland-ctl" ]; then
        rm -f "$CTL_LINK"
        say "    removed $CTL_LINK"
    fi
    for f in /usr/local/bin/cortland-ctl /usr/local/bin/cortland-agent-status; do
        case "$(readlink "$f" 2>/dev/null)" in
            "$MAC_APP"/*) say "    $f still points into the removed app; remove it with: sudo rm $f" ;;
        esac
    done
    step "Removed. Settings and sessions stay in ~/.config/cortland and ~/Library/Application Support/Cortland."
    say "Agent hooks Cortland added (Preferences → Agents) stay too; remove them there first if you want them gone."
}

if [ "$is_mac" = 1 ]; then
    mac_checks
    if [ "$action" = uninstall ]; then uninstall_mac; else install_mac; fi
    return 0
fi

if [ "$action" = uninstall ]; then
    if is_arch && pacman -Qq cortland >/dev/null 2>&1; then
        agent_hooks_note
        uninstall_arch
        if [ -d "$APPS" ]; then uninstall_appimage; else agent_hooks_left; fi
    else
        if [ -d "$APPS" ] || [ -e "$BIN/cortland" ]; then agent_hooks_note; fi
        uninstall_appimage
    fi
elif is_arch && [ -z "$url" ]; then
    install_arch
else
    install_appimage
fi
}

main "$@"
