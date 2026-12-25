#pragma once

#include "sandboxsessions.h"

#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

// Sandboxed panes (Linux): a pane's program runs inside bubblewrap, in its own
// mount namespace that holds the system read-only, the pane's workspace
// read-write, and a fresh, empty home with only what shells and agents need
// mounted back into it. Credentials (~/.ssh, ~/.aws, ~/.gnupg, a login saved in
// ~/.cargo, ...) and the rest of home are never there unless the person lists
// them in config.toml.
//
// What's writable inside is kept from becoming a way to run something later
// outside: git's config and hooks, agents' settings, hooks, skills and
// plugins, and a project's agent settings are mounted read-only; the control
// socket inside is a separate, restricted one (Automation); and the
// environment is reduced to an allowlist.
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
    // Cortland's control socket path as programs inside see it
    // (CORTLAND_SOCKET_PATH). The restricted socket is mounted there; with
    // none, the path is masked so the real socket can't be reached.
    QString socketPath;
    // The restricted socket for sandboxed panes (Automation::sandboxSocketPath),
    // in a folder of its own: that folder is mounted, and socketPath inside
    // is a link into it.
    QString sandboxSocketPath;
    // The cortlandd PTY daemon socket: always masked so sandboxed panes cannot
    // reach or control other sessions.
    QString daemonSocketPath;
    bool allowNetwork = true;
    // From [sandbox] extra_rw / extra_ro (and a matching profile); ~ is
    // expanded and paths that don't exist are skipped.
    QStringList extraReadWrite;
    QStringList extraReadOnly;
    // The pane's own proof folder (proofdir.h), mounted read-write at the same
    // path; the other panes' stay out of reach.
    QString proofDir;
    // Environment variables to remove inside (envToUnset). Names only, so no
    // value ever appears on bwrap's command line.
    QStringList unsetEnv;
    // A pane's own variables ("NAME=VALUE", from the request's env), set
    // inside with --setenv after unsetEnv. They're kept out of bwrap's own
    // environment, so they take effect only in the sandboxed program. Their
    // values are on bwrap's command line, where the person's other processes
    // can read them (as they can the pane's own environment).
    QStringList setEnv;
    // A private copy of ~/.claude.json for this pane, without other projects
    // (writeClaudeStateCopy), mounted read-write in its place: Claude Code
    // keeps its state there, but also its MCP servers, so the real file is
    // never handed in. Changes are discarded.
    QString claudeStateCopy;
    // The pane's own folder for conversations (sandboxsessions::preparePane),
    // which takes the place of the folders holding every project's; what's
    // written there is linked into the real ones. Empty: a private tmpfs does,
    // and what no mounted folder holds is discarded.
    QString sessionsDir;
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
// What `opts` mounts, for deciding whose conversations a pane sees.
sandboxsessions::Workspace sessionWorkspace(const Options& opts);
// Where a sandboxed pane starts and what it mounts. `confine` (a pane's
// sandboxConfine) is {root, gitCommonDir}: when it has `root`, the workspace
// is exactly that (none when it is empty or gone) and the start directory
// stays inside it; `gitCommonDir`, when present, is used as given rather
// than read from the workspace's .git, which a sandbox can write. Without
// `root`, the workspace is the repository holding `startDirectory`.
struct Placement {
    QString workspaceRoot;
    QString gitCommonDir;
    QString workingDirectory;
};
Placement place(const QString& startDirectory, const QVariantMap& confine, const QString& homeDir = {});

// Whether a workspace gets mounted: not home itself, nothing holding home,
// and not "/" (any of those would hand the whole home back).
bool mountsWorkspace(const QString& workspaceRoot, const QString& homeDir = {});

// bwrap's arguments (not including bwrap itself) to run `program` with
// `args` under `opts`. Depends only on its inputs and on which paths exist.
QStringList buildArgs(const QString& program, const QStringList& args, const Options& opts);

// Creates, on the host, harmless stand-ins for agent and git configuration
// that's missing (an empty settings file, an empty hooks folder), so that
// buildArgs can mount them read-only: otherwise a sandboxed program could
// create them and have them read later outside. Only inside folders that
// already exist; returns what it created. Also makes the workspace's folders
// for agents' conversations (sandboxsessions::stores), so they can be mounted.
QStringList ensureProtectedPlaceholders(const Options& opts);

// Home-relative paths that are never mounted unless listed explicitly.
const QStringList& sensitiveHomePaths();

// The environment kept inside: everything else in `names` is returned, to
// be unset. `keep` adds names (Cortland's own variables, [sandbox] env).
QStringList envToUnset(const QStringList& names, const QStringList& keep = {});

// What a pane can reach, for deciding whether one sandboxed pane may drive
// another. `root` is the workspace mounted read-write, empty when none is.
struct Confinement {
    bool sandboxed = false;
    QString root;
    bool network = true;
};
// Whether a request from `caller` may type into, read, or close `target`:
// always from an unsandboxed caller; from a sandboxed one, only into a
// sandboxed target that can't reach more than it can (its workspace is the
// caller's or inside it, and it's offline if the caller is).
bool mayDrive(const Confinement& caller, const Confinement& target);

// [[sandbox.profile]]: settings for workspaces under `path` (a repository,
// so its worktrees match too).
struct Profile {
    QString path;
    QStringList extraReadWrite;
    QStringList extraReadOnly;
    QStringList env;
    bool allowNetwork = true;
};
QList<Profile> parseProfiles(const QVariantList& list, const QString& homeDir = {});
// The profile with the longest path holding `workspaceRoot` or
// `mainRepository`; nullptr when none does.
const Profile* matchProfile(const QList<Profile>& profiles, const QString& workspaceRoot,
                            const QString& mainRepository);

// Writes `copy`, a sandbox's private stand-in for ~/.claude.json
// (claudeStateCopy; `stateFile` is only read). Of `projects` it keeps the
// workspace's entries, and for a linked worktree the main repository's, where
// Claude Code files a worktree's settings; of a folder around those, only that
// it is trusted. Paths of other checkouts go too. The rest stays as it was,
// with the user-level MCP servers and their keys. When the file can't be read
// or isn't JSON, the copy is an empty object and `problem` says why, never the
// file as it is. False when no copy was written.
bool writeClaudeStateCopy(const QString& stateFile, const QString& copy, const Placement& placement,
                          const QString& homeDir = {}, QString* problem = nullptr);

// Marks each of `dirs` trusted (projects[<dir>].hasTrustDialogAccepted) in
// a Claude Code state file, so Claude Code starts there without its folder
// trust prompt. Only ever for a sandbox's private copy (claudeStateCopy),
// never the real ~/.claude.json: a queue worker (docs/queue.md) starts with
// nobody there to answer the prompt. Other fields are kept as they were.
bool trustInClaudeState(const QString& stateFile, const QStringList& dirs, QString* error = nullptr);

// Mounts from bwrap arguments, for pane_sandbox_info: [{path, mode}] where
// mode is "rw", "ro", or "tmpfs".
QVariantList describeMounts(const QStringList& bwrapArgs);

} // namespace Sandbox
