#pragma once

#include "allowedhosts.h"
#include "codexsandbox.h"
#include "sandboxsessions.h"

#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <optional>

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

// The "only listed hosts" network ([sandbox] allow_hosts): the sandbox has no
// network, and its programs go through a proxy outside it (sandboxproxy.h).
struct ListedNetwork {
    // As listed; one that isn't a host allows nothing (AllowedHosts).
    QStringList hosts;
    // The proxy's socket, in a folder of its own. The folder is mounted, so a
    // cortlandd that takes over can bind it again.
    QString socketPath;
    // cortland-sandbox-net (netHelperPath).
    QString helper;
};
// The bwrap arguments for it, to come after every other mount and variable, and
// what then goes before the program.
QStringList listedNetworkArgs(const ListedNetwork& net);
QStringList listedNetworkCommand();
// The hosts a sandbox with these bwrap arguments was limited to; nullopt when
// it wasn't (it's offline, or has the whole network).
std::optional<QStringList> listedHosts(const QStringList& bwrapArgs);
// `bwrapArgs` (without the program) with none of listedNetworkArgs: offline.
QStringList withoutListedNetwork(const QStringList& bwrapArgs);

// Where a proxy's socket goes, for a sandbox named `name`, new for each one: in
// a folder of its own, always short enough for a socket. Its folder's parent is
// one of listedNetworkFolders.
QString proxySocketPath(const QString& name);
// The folders that hold every sandbox's proxy socket. Never visible inside one,
// even through the person's extra_ro: another's may allow more.
QStringList listedNetworkFolders();
// cortland-sandbox-net beside cortlandd: in this program's folder (cortlandd),
// or in the one setNetHelperFolder names. Empty when it isn't there.
QString netHelperPath();
void setNetHelperFolder(std::function<QString()> folder);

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
    // Only the listed hosts, whatever allowNetwork says.
    std::optional<ListedNetwork> listed;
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
    // The workspace's own stand-in for ~/.codex (codexsandbox::prepare). Empty:
    // a private tmpfs is, without a login, and what Codex saves is discarded.
    QString codexDir;
    // The same for ~/.gemini/antigravity-cli (agysandbox::prepare), and the file
    // bwrap locks while the sandbox runs.
    QString agyDir;
    QString agyLock;
    // The same for ~/.grok (groksandbox::prepare), and what stands in there for
    // settings the person doesn't have (groksandbox::standInFolder).
    QString grokDir;
    QString grokStandIns;
    // The script programs inside run in place of xdg-open
    // (shellintegration::linkOpener): mounted over the system's real file,
    // `xdgOpen` or what it links to, where there is one. Empty: nothing is.
    QString linkOpener;
    QString xdgOpen = QStringLiteral("/usr/bin/xdg-open");
    // False for a program that's no agent (a formatter): none of the agents'
    // folders, which hold logins and are writable, and none of their state.
    bool agents = true;
    // The home directory to rebuild; QDir::homePath() when empty. (Tests
    // point it at a scratch home.)
    QString homeDir;
};

// The shared git directory when `workspaceRoot` is a linked worktree or a
// submodule (its .git is a file reading "gitdir: ..."); empty otherwise. Only
// when the repository points back at this workspace, since anyone can write a
// .git file: a worktree must be registered in the repository's worktrees
// folder, and a submodule's core.worktree must name it. A repository made
// with --separate-git-dir has nothing pointing back, so it gives empty too.
QString resolveGitCommonDir(const QString& workspaceRoot);
// The repository or worktree root containing `directory`, or `directory`
// itself when it isn't in one.
QString workspaceRootFor(const QString& directory);
// What `opts` mounts, for deciding whose conversations a pane sees.
sandboxsessions::Workspace sessionWorkspace(const Options& opts);
// What buildArgs mounts inside ~/.codex, for codexsandbox::prepare, and inside
// ~/.gemini/antigravity-cli, for agysandbox::prepare.
QList<codexsandbox::MountPoint> codexMounts(const QString& homeDir = {});
QList<codexsandbox::MountPoint> agyMounts(const QString& homeDir = {});
// `bwrapArgs` for a check rather than a pane: without the workspace's agy
// conversations, whose links outside depend on what has them mounted.
QStringList withoutAgy(const QStringList& bwrapArgs);
// Where a sandboxed pane starts and what it mounts. `confine` (a pane's
// sandboxConfine) is {root, gitCommonDir}: when it has `root`, the workspace
// is exactly that (none when it is empty or gone) and the start directory
// stays inside it. `gitCommonDir`, when present, can only lose access: it is
// kept while resolveGitCommonDir(root) still gives the same directory, and is
// empty otherwise. One saved as empty stays empty, whatever the workspace's
// .git says now, since a sandbox can write that. Without the key, it is
// resolved from `root`. Without `root`, the workspace is the repository
// holding `startDirectory`.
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
    // With `network`: only these hosts; nullopt for all.
    std::optional<QStringList> hosts = std::nullopt;
};
// Whether a request from `caller` may type into, read, or close `target`:
// always from an unsandboxed caller; from a sandboxed one, only into a
// sandboxed target that can't reach more than it can (its workspace is the
// caller's or inside it, it's offline if the caller is, and it's limited to
// hosts the caller can reach too if the caller is limited).
bool mayDrive(const Confinement& caller, const Confinement& target);

// [[sandbox.profile]]: settings for workspaces under `path` (a repository,
// so its worktrees match too).
struct Profile {
    QString path;
    QStringList extraReadWrite;
    QStringList extraReadOnly;
    QStringList env;
    bool allowNetwork = true;
    std::optional<QStringList> hosts;  // allow_hosts; nullopt when it isn't there
};
// An allow_hosts value from config.toml: nullopt only when the key isn't there.
// Anything else limits: an empty list, or a value that isn't one, allows nothing.
// Inline, as Config is built without the rest of this in cortland-api.
inline std::optional<QStringList> hostList(const QVariant& value) {
    if (!value.isValid()) return std::nullopt;
    QStringList out;
    const QVariantList entries =
        value.typeId() == QMetaType::QString ? QVariantList{value} : value.toList();
    for (const QVariant& v : entries) {
        // One with a space in it can't be a host, and would read as two.
        const QString host = v.toString().simplified().replace(' ', '_');
        if (!host.isEmpty() && !out.contains(host)) out << host;
    }
    return out;
}
// [sandbox] allow_hosts and a profile's together: every host either lists, and
// no limit only when neither has the key.
std::optional<QStringList> combineHosts(const std::optional<QStringList>& global,
                                        const std::optional<QStringList>& profile);
// `hosts`, unless that is more than `most` allows: then `most`.
std::optional<QStringList> hostsAtMost(const std::optional<QStringList>& hosts, const QStringList& most);

// What config.toml would need for a limited pane to reach a host it was
// refused. An agent can't do this: only the person's config.toml counts.
struct AllowHost {
    // The whole allow_hosts line with the host added, and the table it goes
    // in: it takes the place of the one there. Empty when none would help.
    QString line;
    QString table;
    // Then why: it's an address, it's allowed there by now, ...
    QString note;
};
// `paneHosts` is what the pane started with; `global` and `profile` (null when
// none matches) are config.toml's now.
AllowHost allowHost(const RefusedHosts::Host& host, const QStringList& paneHosts,
                    const std::optional<QStringList>& global, const Profile* profile);
// The same for each of a pane's, for pane_sandbox_info and the window:
// [{host, port, count, config_line, config_table | note}].
QJsonArray describeRefused(const RefusedHosts& refused, const QStringList& paneHosts,
                           const std::optional<QStringList>& global, const Profile* profile);
// "offline", "listed" (only these hosts) or "open".
inline QString networkMode(bool allowNetwork, bool hostsLimited) {
    return !allowNetwork ? QStringLiteral("offline") : hostsLimited ? QStringLiteral("listed") : QStringLiteral("open");
}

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
