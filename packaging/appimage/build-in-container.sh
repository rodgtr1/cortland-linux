#!/bin/sh
# Runs inside the AppImage builder (packaging/Dockerfile.appimage-builder),
# started by bin/build-appimage. Expects:
#   /work/src         the source tree (copied by bin/build-appimage)
#   /work/static      cortlandd + helpers, static (bin/package-cortlandd)
#   /work/remote      the remote cortlandd package (manifest + tarball), optional
#   /work/out         where the AppImage and its .sha256 go
#   BUILD_ID, VERSION, ARCH
# Persistent between runs, for speed: /work/third_party, /work/download,
# /work/build, /work/ccache.
set -eu

: "${BUILD_ID:?}" "${VERSION:?}" "${ARCH:=x86_64}"
SRC=/work/src
export CCACHE_DIR=/work/ccache CCACHE_TEMPDIR=/work/ccache/tmp CORTLAND_DOWNLOAD_DIR=/work/download
unset XDG_RUNTIME_DIR
mkdir -p /work/third_party /work/download /work/build /work/out "$CCACHE_DIR"
ln -sfn /work/third_party "$SRC/third_party"

# libghostty-vt and the grammars, built here against glibc 2.35. Rebuilt
# when their pinned inputs change.
stamp="$(cat "$SRC/bin/fetch-ghostty-vt" "$SRC/bin/fetch-tree-sitter-grammars" "$SRC/mise.toml" | sha256sum | cut -c1-16)"
if [ "$(cat /work/third_party/.stamp 2>/dev/null)" != "$stamp" ] ||
    [ ! -f /work/third_party/ghostty-vt/lib/libghostty-vt.a ] ||
    [ ! -f /work/third_party/tree-sitter-grammars/libgrammars.a ]; then
    find /work/third_party -mindepth 1 -maxdepth 1 ! -name download -exec rm -rf {} +
    "$SRC/bin/fetch-ghostty-vt"
    "$SRC/bin/fetch-tree-sitter-grammars"
    echo "$stamp" > /work/third_party/.stamp
fi

echo "==> Building cortland ($BUILD_ID) against Qt $(qmake -query QT_VERSION)"
cd /work/build
qmake "$SRC/cortland.pro" \
    "CORTLAND_BUILD_ID_OVERRIDE=$BUILD_ID" \
    "CONFIG-=force_debug_info" \
    "QMAKE_CC=ccache gcc" "QMAKE_CXX=ccache g++" \
    "QMAKE_LFLAGS+=-Wl,--gc-sections"
make -j"$(nproc)"
strip --strip-all cortland

APPDIR=/work/AppDir
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/share/applications" "$APPDIR/usr/share/icons/hicolor/512x512/apps"
cp cortland "$APPDIR/usr/bin/cortland"
cp "$SRC/pkgbuild/cortland.desktop" "$APPDIR/usr/share/applications/cortland.desktop"
cp "$SRC/pkgbuild/cortland.png" "$APPDIR/usr/share/icons/hicolor/512x512/apps/cortland.png"

# Plugins the Qt plugin doesn't pick up by itself: Wayland (shell
# integrations, client-side decorations, EGL), X11, input methods, images
# (incl. SVG), icon engines, TLS. Copied first; linuxdeploy then bundles
# their dependencies.
QT_PLUGINS="$(qmake -query QT_INSTALL_PLUGINS)"
for d in platforms wayland-shell-integration wayland-decoration-client wayland-graphics-integration-client \
    xcbglintegrations platforminputcontexts imageformats iconengines tls sqldrivers networkinformation; do
    [ -d "$QT_PLUGINS/$d" ] || continue
    mkdir -p "$APPDIR/usr/plugins/$d"
    cp -a "$QT_PLUGINS/$d/." "$APPDIR/usr/plugins/$d/"
done
# Only the platforms a desktop uses, plus offscreen for headless runs.
find "$APPDIR/usr/plugins/platforms" -type f ! -name libqwayland.so ! -name libqxcb.so ! -name libqoffscreen.so -delete
# SQLite is the only SQL driver used.
find "$APPDIR/usr/plugins/sqldrivers" -type f ! -name libqsqlite.so -delete

echo "==> Bundling Qt with linuxdeploy"
export QMAKE="$(command -v qmake)" QML_SOURCES_PATHS="$SRC/src" APPIMAGE_EXTRACT_AND_RUN=1 NO_STRIP=0
export EXTRA_PLATFORM_PLUGINS="libqwayland.so;libqxcb.so;libqoffscreen.so"
export EXTRA_QT_MODULES="waylandclient;svg"
export LD_LIBRARY_PATH="$(qmake -query QT_INSTALL_LIBS)"
linuxdeploy --appdir "$APPDIR" \
    --executable "$APPDIR/usr/bin/cortland" \
    --desktop-file "$APPDIR/usr/share/applications/cortland.desktop" \
    --icon-file "$APPDIR/usr/share/icons/hicolor/512x512/apps/cortland.png" \
    $(find "$APPDIR/usr/plugins" -name '*.so' -printf '--deploy-deps-only=%p ') \
    --plugin qt
unset LD_LIBRARY_PATH
# linuxdeploy's exclude list skips libgpg-error as "on every system", but
# the libgcrypt it bundles (Ubuntu's libdbus -> libsystemd -> libgcrypt)
# needs it and a minimal Fedora lacks it. Small and ABI-stable: bundle it.
for lib in libgpg-error.so.0; do
    if [ -f "$APPDIR/usr/lib/libgcrypt.so.20" ] && [ ! -e "$APPDIR/usr/lib/$lib" ]; then
        cp -L "/lib/x86_64-linux-gnu/$lib" "$APPDIR/usr/lib/$lib"
    fi
done

# Our own AppRun: no environment set (see packaging/appimage/AppRun).
rm -f "$APPDIR/AppRun" "$APPDIR/AppRun.wrapped"
rm -rf "$APPDIR/apprun-hooks"
cp "$SRC/packaging/appimage/AppRun" "$APPDIR/AppRun"
chmod 755 "$APPDIR/AppRun"

# cortlandd and the helpers: static (no Qt, no ICU), so the app can copy them
# to a stable folder that outlives the AppImage mount (src/portableruntime.h).
for f in cortlandd cortland-agent-status cortland-telemetry cortland-ctl cortland-sandbox-net; do
    install -m755 "/work/static/$f" "$APPDIR/usr/bin/$f"
done
mkdir -p "$APPDIR/usr/share/cortland"
echo "$BUILD_ID" > "$APPDIR/usr/share/cortland/portable"
if [ -f /work/remote/manifest.json ]; then
    mkdir -p "$APPDIR/usr/share/cortland/remote"
    cp /work/remote/manifest.json /work/remote/cortlandd-*.tar.gz /work/remote/cortlandd-*.tar.gz.sha256 \
        "$APPDIR/usr/share/cortland/remote/"
fi
install -Dm644 "$SRC/LICENSE" "$APPDIR/usr/share/licenses/cortland/LICENSE"
install -Dm644 "$SRC/THIRD_PARTY_NOTICES.md" "$APPDIR/usr/share/licenses/cortland/THIRD_PARTY_NOTICES.md"

# Sanity: the GUI's build id matches the daemon's, and nothing needs a newer
# glibc than this base's.
gui_id="$(strings -el "$APPDIR/usr/bin/cortland" | grep -oE -m1 "${VERSION}-[0-9A-Za-z-]+" || true)"
daemon_id="$("$APPDIR/usr/bin/cortlandd" --build-id)"
if [ "$gui_id" != "$BUILD_ID" ] || [ "$daemon_id" != "$BUILD_ID" ]; then
    echo "error: build id mismatch (want $BUILD_ID, cortland '$gui_id', cortlandd '$daemon_id')" >&2
    exit 1
fi
max_glibc="$(find "$APPDIR" -type f \( -name '*.so*' -o -perm -u+x \) -exec sh -c 'file -b "$1" | grep -q ELF && objdump -T "$1" 2>/dev/null' _ {} \; |
    grep -oE 'GLIBC_[0-9]+\.[0-9]+(\.[0-9]+)?' | sort -Vu | tail -n1)"
echo "Highest glibc symbol needed: $max_glibc"

OUT="/work/out/Cortland-${VERSION}-${ARCH}.AppImage"
echo "==> Packing $OUT"
rm -f "$OUT"
ARCH="$ARCH" appimagetool --no-appstream --runtime-file "/opt/appimage/runtime-$ARCH" "$APPDIR" "$OUT"
(cd /work/out && sha256sum "$(basename "$OUT")" > "$(basename "$OUT").sha256")
du -sh "$APPDIR" | sed 's/^/AppDir (unpacked): /'
ls -l "$OUT"
