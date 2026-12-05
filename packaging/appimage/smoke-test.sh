#!/bin/sh
# Smoke-tests a Cortland AppImage in a clean distro container, with no Qt on
# the host and no FUSE:
#
#   packaging/appimage/smoke-test.sh [--docker podman] --image ubuntu:24.04 Cortland-0.1.2-x86_64.AppImage
#
# 1. The AppImage itself (--appimage-extract-and-run, as without FUSE) starts
#    offscreen, opens a pane, and cortland-ctl ping answers from it.
# 2. cortlandd runs from ~/.local/share/cortland/runtime/<build id>/ and keeps
#    running after the app quits and its bundle is gone.
# 3. The helpers in ~/.local/bin run and link no Qt.
# 4. install.sh installs it (served over local HTTP), the installed app
#    starts, an "upgrade" to another build id takes over the daemon from the
#    new runtime folder and prunes the old one, a re-run is a no-op, and
#    --uninstall removes it all.
set -eu

HERE="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
ROOT="$(CDPATH= cd -- "$HERE/../.." && pwd)"
DOCKER="${DOCKER:-}"
IMAGE=""
while [ $# -gt 0 ]; do
    case "$1" in
        --docker) DOCKER="$2"; shift 2 ;;
        --image) IMAGE="$2"; shift 2 ;;
        -*) echo "unknown option $1" >&2; exit 2 ;;
        *) break ;;
    esac
done
[ $# -eq 1 ] && [ -n "$IMAGE" ] || { echo "usage: $0 [--docker CMD] --image IMAGE APPIMAGE" >&2; exit 2; }
APPIMAGE="$(readlink -f "$1")"
[ -f "$APPIMAGE" ] && [ -f "$APPIMAGE.sha256" ] || { echo "missing $1 or its .sha256" >&2; exit 2; }
if [ -z "$DOCKER" ]; then
    if docker info >/dev/null 2>&1; then DOCKER=docker; else DOCKER=podman; fi
fi

# shellcheck disable=SC2086
exec $DOCKER run --rm --init \
    -v "$(dirname "$APPIMAGE"):/in:ro" \
    -v "$ROOT/install.sh:/install.sh:ro" \
    -v "$HERE/smoke-inside.sh:/smoke-inside.sh:ro" \
    -e "APPIMAGE_NAME=$(basename "$APPIMAGE")" \
    "$IMAGE" sh /smoke-inside.sh
