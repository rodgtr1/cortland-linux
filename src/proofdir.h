#pragma once

#include <QString>

// Each pane's scratch folder for building proof (a script, the JSON, a
// screenshot): outside every repository, private to the user, and one per
// pane. Its agent hears of it as $CORTLAND_PROOF_DIR, and writes there are
// allowed without asking (approval::decide).
namespace proofdir {

// Where the panes' folders are: beside the pasted images (droppaths.h), in
// $XDG_RUNTIME_DIR/cortland/proof, else the cache folder (on a managed remote
// host, Cortland's own folder there). If that's inside a repository,
// /tmp/cortland-proof-<uid>.
QString baseDirectory();

// Whether `path` or a folder above it, links resolved, has a .git (a folder, or
// a worktree's file). `path` needn't exist yet.
bool inRepository(const QString& path);

// Makes the pane's folder if needed, owner-only, and returns its canonical
// path. Empty with no pane id, or when the folder can't be made, is a link or
// would be in a repository.
QString ensure(const QString& paneId, const QString& base = baseDirectory());

// Marks a folder as in use, so pruneOld leaves it; makes it again if it's gone.
void keep(const QString& directory);

// Deletes panes' folders not used for `maxAgeSeconds` (a week by default),
// never following a link. cortlandd runs it, after keep() for each pane it
// still has. Returns how many went.
int pruneOld(const QString& base = baseDirectory(), qint64 maxAgeSeconds = 7 * 24 * 60 * 60);

}  // namespace proofdir
