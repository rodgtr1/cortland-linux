#pragma once

#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <optional>

class Config;

// Shared pane launch builder used by both TerminalView (window-spawned panes)
// and cortlandd (headless task_spawn / pane_split) so environment, argv
// wrapping, shell integration, and sandbox confinement cannot drift.
namespace panelaunch {

struct ConfigFields {
    QString shellProgram;
    QStringList shellArgs;
    bool shellIntegration = true;
    bool sandboxEnabled = false;
    bool sandboxAllowNetwork = true;
    std::optional<QStringList> sandboxHosts;  // allow_hosts; nullopt: not limited
    QVariantList sandboxProfiles;
    QStringList sandboxExtraRw;
    QStringList sandboxExtraRo;
    QStringList sandboxEnv;
};

struct Request {
    QString paneId;
    QString startDirectory;
    QStringList argv;      // worker command argv (empty for shell / -e)
    QString command;       // -e command line (empty for shell / worker)
    QStringList baseEnv;   // empty -> current process environment
    QStringList extraEnv;  // per-pane / request env entries ("KEY=VALUE")
    QString controlSocketPath;
    QString sandboxSocketPath;
    QString daemonSocketPath;
    QString appVersion;
    std::optional<bool> sandboxed;
    std::optional<bool> sandboxAllowNetwork;
    // {root, gitCommonDir} (Sandbox::place) and hostsAtMost: the hosts of the
    // sandboxed pane that asked for this one, which it can't go beyond.
    QVariantMap sandboxConfine;
    // For a session already running, to build its sandbox again: sandboxHosts is
    // what it started with (nullopt: no limit), whatever config.toml says now.
    bool sandboxHostsKnown = false;
    std::optional<QStringList> sandboxHosts;
    // A queue worker: its workspace is trusted in the sandbox's copy of
    // ~/.claude.json, so Claude Code starts without its trust prompt.
    bool sandboxTrustWorkspace = false;
    // More paths for this pane only, on top of [sandbox] extra_ro / extra_rw.
    QStringList sandboxExtraRo;
    QStringList sandboxExtraRw;
};

struct Spec {
    QString paneId;
    QString shellProgram;
    QStringList shellArgs;
    QStringList argv;      // worker command argv (empty for shell / -e)
    QString command;       // -e command line (empty for shell / worker)
    QString startDirectory;
    QStringList baseEnv;   // empty -> current process environment
    QStringList extraEnv;  // per-pane / request env entries
    QString controlSocketPath;
    QString sandboxSocketPath;
    QString daemonSocketPath;
    QString appVersion;
    bool shellIntegration = true;
    bool sandboxed = false;
    bool sandboxAllowNetwork = true;
    std::optional<QStringList> sandboxHosts;  // [sandbox] allow_hosts, or Request::sandboxHosts when known
    bool sandboxHostsKnown = false;
    QVariantMap sandboxConfine;
    bool sandboxClaudeState = true;  // give the sandbox its own copy of ~/.claude.json
    bool sandboxTrustWorkspace = false;  // Request::sandboxTrustWorkspace
    QVariantList sandboxProfiles;
    QStringList sandboxExtraRw;
    QStringList sandboxExtraRo;
    QStringList sandboxEnv;
};

// Reads shell and sandbox settings from `config` (or defaults when null).
ConfigFields configFields(const Config* config);

// Builds a Launch Spec from config fields + per-pane request; shared by both
// TerminalView and cortlandd so neither path can drift.
Spec buildSpec(const ConfigFields& cfg, const Request& req);

struct Result {
    bool ok = false;
    QString error;
    QString notice;
    QString program;
    QStringList args;
    QString workingDirectory;
    // Cortland + extra env entries (before base merge). For a sandboxed pane,
    // Cortland's only: the extra entries are in sandboxArgs as --setenv.
    QStringList env;
    QStringList mergedEnv;  // Full merged env ready for Pty::setReplaceEnvironment(true)
    bool scopedToSelf = false;
    bool sandboxAllowNetwork = true;
    // The only hosts it can reach; nullopt when it's offline or not limited.
    std::optional<QStringList> sandboxHosts;
    // With them: where their proxy (SandboxProxy) must listen before this starts.
    QString sandboxProxySocket;
    QString sandboxRoot;
    QString sandboxGitCommonDir;
    QStringList sandboxArgs;
    bool sandboxGitConfigProtected = false;
    QString claudeStateCopy;
    QString proofDir;  // the pane's proof folder (proofdir.h), $CORTLAND_PROOF_DIR; empty without a pane id
};

// Where sandboxed panes' own folders for agents' conversations are
// (sandboxsessions::preparePane).
QString sandboxSessionsBase();

// Where the folders are that take the place of agents' own in the sandboxes of
// each workspace (codexsandbox::prepare).
QString sandboxAgentsBase();

// Prepares program, args, workingDirectory, env, mergedEnv, and sandbox
// settings for a new pane.
Result prepare(const Spec& spec);

// The private folder for the sandboxes' copies of ~/.claude.json, made if
// missing; empty when it can't be made or isn't this user's alone.
QString claudeStateFolder();

// True when `sandboxArgs` mounts the repository's git config read-only, its
// config.worktree and a linked worktree's own included, so host-side git
// commands (worktree_list/ensure) cannot read sandbox-written git config.
bool isGitConfigProtected(const QString& workspaceRoot, const QString& gitCommonDir, const QStringList& sandboxArgs);

} // namespace panelaunch
