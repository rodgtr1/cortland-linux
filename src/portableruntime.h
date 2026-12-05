#pragma once

#include <QString>

// Cortland run from a relocatable bundle: the AppImage (mounted under
// /tmp/.mount_* only while the window is open) or the tree install.sh
// extracts from it. cortlandd outlives the window and the agent hooks run the
// helpers long after, so neither may run from the bundle itself. They are
// copied once per build to ~/.local/share/cortland/runtime/<build id>/ and
// run from there; the bundle's copies are static (no Qt or ICU on the host
// needed). runtime/current points at the newest, for paths written into
// config files. A build's folder is removed once a newer one is staged and
// no process runs from it.
namespace portableruntime {

// Call first thing in main(), before any QProcess: records whether this is
// a bundle and removes the AppImage runtime's variables (APPIMAGE, APPDIR,
// ARGV0, OWD) so the shells in panes don't inherit them.
void captureEnvironment();

// True when the app runs from a bundle (the marker file
// <appdir>/../share/cortland/portable exists, or APPIMAGE was set).
bool active();

// The stable folder holding this build's cortlandd and helpers, staged on
// first use; empty when not active() or staging failed.
QString runtimeDirectory();

// <data>/cortland/runtime/current: stable across upgrades, for paths that
// are written into config files (the bar module, hooks).
QString currentDirectory();

// The AppImage file the app was started from ($APPIMAGE), if any.
QString appImagePath();

// Removes other builds' folders no process runs from any more: called as
// the app quits, after an upgrade's takeover has stopped the old daemon.
void pruneUnused();

// Test hooks: stage from `bundleBin` into `root` for `buildId`; prunes
// other builds no process uses. Returns the staged folder or empty.
QString stage(const QString& bundleBin, const QString& root, const QString& buildId, QString* error = nullptr);
void prune(const QString& root, const QString& keep);

} // namespace portableruntime
