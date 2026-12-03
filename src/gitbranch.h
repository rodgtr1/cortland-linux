#pragma once

#include <QString>

namespace git {

// The repository a directory is in and its current branch, read straight
// from the git directory's HEAD file: no git process, so it is cheap enough
// to refresh at every prompt. `branch` is the short commit for a detached
// HEAD, and both fields are empty outside a repository.
struct HeadInfo {
    QString root;
    QString branch;
    // A linked worktree (its .git is a file), for the tab's worktree glyph.
    bool linkedWorktree = false;
};
HeadInfo headAt(const QString& directory);
// Always reads the local disk (used by cortlandd's FsRequest("head") handler).
HeadInfo headAtLocal(const QString& directory);

} // namespace git
