#pragma once

#include <QString>
#include <QStringList>

// Sandboxed panes (Linux): a pane's program runs inside bubblewrap, in its own
// mount namespace that holds the system read-only, the pane's workspace
// read-write, and a fresh, empty home with only what shells and agents need
// mounted back into it. Credentials (~/.ssh, ~/.aws, ~/.gnupg, ...) and the
// rest of home are never there unless the person lists them in config.toml.
namespace Sandbox {

// bwrap on PATH, or the override; empty when there is none.
QString bwrapPath();
bool available();
// For tests: a bwrap to use instead of PATH's ("" restores PATH lookup).
void setBwrapPathOverride(const QString& path);

struct Options {
    // The repository or worktree root (the pane's directory outside a
    // repository): mounted read-write.
    QString workspaceRoot;
    // When workspaceRoot is a linked worktree, the main repository's .git
    // directory, mounted read-write so git works (resolveGitCommonDir).
    QString gitCommonDir;
    // Where the program starts (--chdir); the workspace root when empty.
    QString workingDirectory;
    // Cortland's control socket, so cortland-ctl and the status hooks reach it.
    QString socketPath;
    bool allowNetwork = true;
    // From [sandbox] extra_rw / extra_ro; ~ is expanded and paths that don't
    // exist are skipped.
    QStringList extraReadWrite;
    QStringList extraReadOnly;
    // The home directory to rebuild; QDir::homePath() when empty. (Tests
    // point it at a scratch home.)
    QString homeDir;
};

// The main repository's .git directory when `workspaceRoot` is a linked
// worktree (its .git is a file reading "gitdir: ..."); empty otherwise.
QString resolveGitCommonDir(const QString& workspaceRoot);
// The repository or worktree root containing `directory`, or `directory`
// itself when it isn't in one.
QString workspaceRootFor(const QString& directory);

// bwrap's arguments (not including bwrap itself) to run `program` with
// `args` under `opts`. Depends only on its inputs and on which paths exist.
QStringList buildArgs(const QString& program, const QStringList& args, const Options& opts);

// Home-relative paths that are never mounted unless listed explicitly.
const QStringList& sensitiveHomePaths();

} // namespace Sandbox
