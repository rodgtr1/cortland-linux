#!/bin/sh
# Installs Cortland, a terminal built for AI agents.
#
#   curl -fsSL https://cortland.app/install.sh | sh
#   curl -fsSL https://cortland.app/install.sh | sh -s -- --version v0.1.2
#   curl -fsSL https://cortland.app/install.sh | sh -s -- --uninstall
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
#   --yes             don't ask (Arch: makepkg/pacman --noconfirm)
#   --url URL         install the AppImage at URL (its checksum at URL.sha256)
#   -h, --help        this help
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
HELPERS="cortland-ctl cortland-agent-status cortland-telemetry cortland-mcp"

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
  --yes             don't ask (Arch: makepkg/pacman --noconfirm)
  --url URL         install the AppImage at URL (its checksum at URL.sha256)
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

uninstall_arch() {
    if pacman -Qq cortland >/dev/null 2>&1; then
        step "Removing the cortland package (sudo pacman -R cortland)"
        stop_daemon /usr/bin/cortlandd
        tty_in sudo pacman -R $noconfirm cortland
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
        [ -e "$BIN/$h" ] || ln -s "$APPS/current/usr/bin/$h" "$BIN/$h"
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

uninstall_appimage() {
    if [ ! -d "$APPS" ] && [ ! -e "$BIN/cortland" ]; then
        say "No Cortland AppImage install found in $ROOT."
        return 0
    fi
    step "Removing Cortland from $ROOT, $BIN, the launcher and icons"
    stop_daemon "$ROOT/runtime/current/cortlandd" "$APPS/current/usr/bin/cortlandd"
    if grep -q "install.sh" "$BIN/cortland" 2>/dev/null; then rm -f "$BIN/cortland"; fi
    for h in $HELPERS; do
        # Only the helpers Cortland put there: links into its folders, or
        # copies of the bundled ones.
        f="$BIN/$h"
        if [ -L "$f" ]; then
            case "$(readlink "$f")" in "$ROOT"/*) rm -f "$f" ;; esac
        elif [ -f "$f" ] && [ -f "$ROOT/runtime/current/$h" ] && cmp -s "$f" "$ROOT/runtime/current/$h"; then
            rm -f "$f"
        fi
    done
    rm -rf "$APPS" "$ROOT/runtime"
    rm -f "$DESKTOP" "$ICON"
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$(dirname "$DESKTOP")" 2>/dev/null || true
    step "Removed. Settings and sessions stay in ~/.config/cortland and $ROOT."
    say "Agent hooks Cortland added (Preferences → Agents) stay too; remove them there first if you want them gone."
}

if [ "$action" = uninstall ]; then
    if is_arch && pacman -Qq cortland >/dev/null 2>&1; then
        uninstall_arch
        [ -d "$APPS" ] && uninstall_appimage
    else
        uninstall_appimage
    fi
elif is_arch && [ -z "$url" ]; then
    install_arch
else
    install_appimage
fi
}

main "$@"
