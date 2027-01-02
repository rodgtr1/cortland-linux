#include "panelaunch.h"

#include "agysandbox.h"
#include "groksandbox.h"
#include "config.h"
#include "droppaths.h"
#include "gitguard.h"
#include "pathutil.h"
#include "proofdir.h"
#include "ptyprocess.h"
#include "sandbox.h"
#include "sandboxnet.h"
#include "shellintegration.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>

namespace panelaunch {
namespace {

QString envLookup(const QStringList& env, const QString& key) {
    const QString prefix = key + QLatin1Char('=');
    for (qsizetype i = env.size() - 1; i >= 0; --i) {
        if (env[i].startsWith(prefix)) return env[i].mid(prefix.size());
    }
    return {};
}

QStringList envKeys(const QStringList& env) {
    QStringList keys;
    keys.reserve(env.size());
    for (const QString& e : env) {
        const qsizetype eq = e.indexOf(QLatin1Char('='));
        if (eq > 0) keys << e.left(eq);
    }
    return keys;
}

} // namespace

ConfigFields configFields(const Config* config) {
    ConfigFields cfg;
    if (!config) return cfg;
    cfg.shellProgram = config->shellProgram();
    cfg.shellArgs = config->shellArgs();
    cfg.shellIntegration = config->shellIntegration();
    cfg.sandboxEnabled = config->sandboxEnabled();
    cfg.sandboxAllowNetwork = config->sandboxAllowNetwork();
    if (config->sandboxHostsLimited()) cfg.sandboxHosts = config->sandboxHosts();
    cfg.sandboxProfiles = config->sandboxProfiles();
    cfg.sandboxExtraRw = config->sandboxExtraRw();
    cfg.sandboxExtraRo = config->sandboxExtraRo();
    cfg.sandboxEnv = config->sandboxEnv();
    return cfg;
}

Spec buildSpec(const ConfigFields& cfg, const Request& req) {
    Spec spec;
    spec.paneId = req.paneId;
    spec.shellProgram = cfg.shellProgram;
    spec.shellArgs = cfg.shellArgs;
    spec.argv = req.argv;
    spec.command = req.command;
    spec.startDirectory = req.startDirectory;
    spec.baseEnv = req.baseEnv;
    spec.extraEnv = req.extraEnv;
    spec.controlSocketPath = req.controlSocketPath;
    spec.sandboxSocketPath = req.sandboxSocketPath;
    spec.daemonSocketPath = req.daemonSocketPath;
    spec.appVersion = req.appVersion;
    spec.shellIntegration = cfg.shellIntegration;
    spec.sandboxed = req.sandboxed.value_or(cfg.sandboxEnabled);
    spec.sandboxAllowNetwork = req.sandboxAllowNetwork.value_or(cfg.sandboxAllowNetwork);
    spec.sandboxHostsKnown = req.sandboxHostsKnown;
    spec.sandboxHosts = req.sandboxHostsKnown ? req.sandboxHosts : cfg.sandboxHosts;
    spec.sandboxConfine = req.sandboxConfine;
    spec.sandboxProfiles = cfg.sandboxProfiles;
    spec.sandboxExtraRw = cfg.sandboxExtraRw + req.sandboxExtraRw;
    spec.sandboxExtraRo = cfg.sandboxExtraRo + req.sandboxExtraRo;
    spec.sandboxTrustWorkspace = req.sandboxTrustWorkspace;
    spec.sandboxEnv = cfg.sandboxEnv;
    return spec;
}

bool isGitConfigProtected(const QString& workspaceRoot, const QString& gitCommonDir, const QStringList& sandboxArgs) {
    if (workspaceRoot.isEmpty()) return false;
    const QString gitDir = QFileInfo(workspaceRoot + QStringLiteral("/.git")).isDir()
                               ? workspaceRoot + QStringLiteral("/.git")
                               : gitCommonDir;
    if (gitDir.isEmpty()) return false;
    QSet<QString> fixed, writable;
    for (int i = 0; i + 2 < sandboxArgs.size() && sandboxArgs[i] != QLatin1String("--"); ++i) {
        if (sandboxArgs[i + 1] != sandboxArgs[i + 2]) continue;
        if (sandboxArgs[i] == QLatin1String("--ro-bind")) fixed.insert(sandboxArgs[i + 1]);
        else if (sandboxArgs[i] == QLatin1String("--bind")) writable.insert(sandboxArgs[i + 1]);
    }
    // A link could be replaced with a file, whatever is mounted there.
    auto worktreeConfigFixed = [&fixed](const QString& dir) {
        const QString file = dir + QStringLiteral("/config.worktree");
        return fixed.contains(file) && !QFileInfo(file).isSymLink();
    };
    if (!fixed.contains(gitDir + QStringLiteral("/config")) || !worktreeConfigFixed(gitDir)) return false;
    // A linked worktree's git directory, mounted read-write but for its pointers.
    return std::all_of(writable.cbegin(), writable.cend(), [&](const QString& dir) {
        return !fixed.contains(dir + QStringLiteral("/commondir")) || worktreeConfigFixed(dir);
    });
}

QString claudeStateFolder() {
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    // The shared temp folder: someone else may have made this name first.
    const QString folder = runtime.isEmpty()
                               ? QDir::tempPath() + QStringLiteral("/cortland-sandbox-%1").arg(::getuid())
                               : runtime + QStringLiteral("/cortland-sandbox");
    return droppaths::ensurePrivateDirectory(folder) ? folder : QString();
}

namespace {

// On a managed remote host Cortland writes only in its own folder (docs/cortlandd.md).
QString stateFolder() {
    return shellintegration::remoteManagedMode() ? shellintegration::baseDirectory() : pathutil::stateDir();
}

}  // namespace

QString sandboxSessionsBase() { return stateFolder() + QStringLiteral("/sandbox-sessions"); }
QString sandboxAgentsBase() { return stateFolder() + QStringLiteral("/sandbox-agents"); }

Result prepare(const Spec& spec) {
    Result out;
    const QStringList baseEnv =
        spec.baseEnv.isEmpty() ? QProcessEnvironment::systemEnvironment().toStringList() : spec.baseEnv;

    QString program = spec.shellProgram;
    if (program.isEmpty()) program = envLookup(baseEnv, QStringLiteral("SHELL"));
    if (program.isEmpty()) program = QStringLiteral("/bin/bash");

    QStringList args = spec.shellArgs;
    if (!spec.argv.isEmpty()) {
        // A worker (pane_split / task_spawn with a command): argv is passed as
        // positional parameters to an interactive shell and never re-parsed,
        // with Cortland's shim directory first on PATH (protocol §8.2).
        const QString shellName = program.section(QLatin1Char('/'), -1);
        args = {QStringLiteral("-i"), QStringLiteral("-c"),
                QStringLiteral("[ -n \"$CORTLAND_SHIM_DIR\" ] && PATH=\"$CORTLAND_SHIM_DIR:$PATH\"; exec \"$@\""),
                QStringLiteral("-") + shellName};
        args += spec.argv;
    } else if (!spec.command.isEmpty()) {
        args = {QStringLiteral("-lc"), spec.command};
    }

    const QString home = QDir::homePath();
    const QString stateBase = shellintegration::baseDirectory();
    const QString appVer = spec.appVersion.isEmpty() ? QCoreApplication::applicationVersion() : spec.appVersion;

    QStringList env = spec.extraEnv;
    env << QStringLiteral("TERM_PROGRAM=Cortland")
        << QStringLiteral("TERM_PROGRAM_VERSION=") + appVer
        << QStringLiteral("CORTLAND_ENV=1")
        << QStringLiteral("CORTLAND_SOCKET_PATH=") + spec.controlSocketPath
        << QStringLiteral("CORTLAND_APPROVAL_MODE=ask")
        << QStringLiteral("CORTLAND_APPROVAL_MODE_FILE=") + stateBase + QStringLiteral("/approval-mode")
        << QStringLiteral("CORTLAND_SHIM_DIR=") + shellintegration::shimDirectory();
    if (!spec.paneId.isEmpty()) env << QStringLiteral("CORTLAND_PANE_ID=") + spec.paneId;
    // Set even when there's none: one inherited would be another pane's.
    out.proofDir = proofdir::ensure(spec.paneId);
    env << QStringLiteral("CORTLAND_PROOF_DIR=") + out.proofDir;

    if (spec.argv.isEmpty() && spec.command.isEmpty() && spec.shellIntegration) {
        shellintegration::prepare(program, args, env);
    }

    QString dir = spec.startDirectory;
    if (dir.startsWith(QLatin1Char('~'))) dir = home + dir.mid(1);

    out.sandboxAllowNetwork = spec.sandboxAllowNetwork;

    if (spec.sandboxed) {
        if (!Sandbox::available()) {
            out.ok = false;
            out.error = QStringLiteral(
                "This pane didn't start: sandboxing needs bubblewrap. Install the bubblewrap package "
                "(it provides bwrap), then open a new sandboxed pane.");
            out.notice = out.error;
            return out;
        }
        const Sandbox::Placement placement = Sandbox::place(dir, spec.sandboxConfine);
        Sandbox::Options opts;
        opts.workspaceRoot = placement.workspaceRoot;
        opts.gitCommonDir = placement.gitCommonDir;
        opts.workingDirectory = placement.workingDirectory;
        dir = placement.workingDirectory;
        opts.socketPath = spec.controlSocketPath;
        opts.sandboxSocketPath = spec.sandboxSocketPath;
        opts.daemonSocketPath = spec.daemonSocketPath;

        const QString mainRepo =
            opts.gitCommonDir.isEmpty() ? opts.workspaceRoot : QFileInfo(opts.gitCommonDir).absolutePath();
        const QList<Sandbox::Profile> profiles = Sandbox::parseProfiles(spec.sandboxProfiles);
        const Sandbox::Profile* profile = Sandbox::matchProfile(profiles, opts.workspaceRoot, mainRepo);
        if (profile && !profile->allowNetwork && out.sandboxAllowNetwork) {
            out.sandboxAllowNetwork = false;
        }
        opts.allowNetwork = out.sandboxAllowNetwork;

        // They hold a socket for each sandbox, so extra_ro or extra_rw must not
        // show them, and only what exists can be covered.
        for (const QString& folder : Sandbox::listedNetworkFolders()) droppaths::ensurePrivateDirectory(folder);
        QStringList hostProblems;
        if (opts.allowNetwork) {
            const QString most = QStringLiteral("hostsAtMost");
            std::optional<QStringList> hosts = spec.sandboxHosts;
            if (!spec.sandboxHostsKnown) {
                hosts = Sandbox::combineHosts(hosts, profile ? profile->hosts : std::nullopt);
                if (spec.sandboxConfine.contains(most))
                    hosts = Sandbox::hostsAtMost(hosts, spec.sandboxConfine.value(most).toStringList());
            }
            if (hosts) {
                const QString helper = Sandbox::netHelperPath();
                if (helper.isEmpty()) {
                    out.error = QStringLiteral(
                        "This pane didn't start: allow_hosts in config.toml limits its network, and the program "
                        "that does it, cortland-sandbox-net, isn't installed beside cortlandd. Reinstall Cortland.");
                    out.notice = out.error;
                    return out;
                }
                AllowedHosts::parse(*hosts, &hostProblems);
                out.sandboxHosts = hosts;
                out.sandboxProxySocket = Sandbox::proxySocketPath(QUuid::createUuid().toString(QUuid::WithoutBraces));
                opts.listed = Sandbox::ListedNetwork{*hosts, out.sandboxProxySocket, helper};
            }
        }
        opts.extraReadWrite = spec.sandboxExtraRw + (profile ? profile->extraReadWrite : QStringList{});
        opts.proofDir = out.proofDir;
        droppaths::ensurePrivateDirectory(droppaths::pasteDirectory());
        opts.extraReadOnly = spec.sandboxExtraRo + (profile ? profile->extraReadOnly : QStringList{}) +
                             QStringList{droppaths::pasteDirectory()};

        // What this pane's own files are named for.
        const QString owner = !spec.paneId.isEmpty() ? spec.paneId : QString::number(QCoreApplication::applicationPid());
        const sandboxsessions::Workspace workspace = Sandbox::sessionWorkspace(opts);
        opts.sessionsDir = sandboxsessions::preparePane(sandboxSessionsBase(), owner, workspace);

        QString claudeStateProblem;
        const QString state = home + QStringLiteral("/.claude.json");
        if (spec.sandboxClaudeState && QFileInfo(state).isFile()) {
            const QString folder = claudeStateFolder();
            const QString copy = folder + QLatin1Char('/') + owner + QStringLiteral(".claude.json");
            if (folder.isEmpty()) {
                claudeStateProblem = QStringLiteral("Cortland couldn't make a private folder for a copy of it");
            } else if (Sandbox::writeClaudeStateCopy(state, copy, placement, home, &claudeStateProblem)) {
                opts.claudeStateCopy = copy;
                out.claudeStateCopy = copy;
                // Only in this copy: the real file is never changed.
                if (spec.sandboxTrustWorkspace && Sandbox::mountsWorkspace(opts.workspaceRoot))
                    Sandbox::trustInClaudeState(copy, {opts.workspaceRoot, opts.workingDirectory});
            }
        }

        // The pane's own variables (the request's env) never reach bwrap's
        // own environment, where something like LD_PRELOAD would act on bwrap
        // itself: they're handed in with --setenv, after the unsets, so they
        // take effect only inside. Cortland's own variables win over them, as
        // they do outside a sandbox.
        const QStringList cortlandEnv = env.mid(spec.extraEnv.size());
        QStringList reserved = envKeys(cortlandEnv);
        reserved << QStringLiteral("CORTLAND_SANDBOX") << QStringLiteral("CORTLAND_SANDBOX_ROOT")
                 << QStringLiteral("CORTLAND_APPROVAL_MODE_FILE") << QLatin1String(kSandboxHostsVariable);
        for (const QString& e : spec.extraEnv) {
            const qsizetype eq = e.indexOf(QLatin1Char('='));
            if (eq > 0 && !reserved.contains(e.left(eq))) opts.setEnv << e;
        }
        env = cortlandEnv;

        const QStringList names = envKeys(baseEnv);
        QStringList keep = spec.sandboxEnv + (profile ? profile->env : QStringList{});
        keep += envKeys(env);
        opts.unsetEnv = Sandbox::envToUnset(names, keep);
        // A program inside that opens a web page has Cortland open it. Not in
        // place of a BROWSER the person passes in, or the pane's own.
        if (const QString opener = shellintegration::linkOpener(); QFileInfo(opener).isExecutable()) {
            opts.linkOpener = opener;
            const QString browser = QStringLiteral("BROWSER");
            const bool theirs = (keep.contains(browser) && !envLookup(baseEnv, browser).isEmpty()) ||
                                envKeys(opts.setEnv).contains(browser);
            if (!theirs) opts.setEnv << browser + QLatin1Char('=') + opener;
        }
        // An outer sandbox's, if Cortland itself runs in one.
        if (names.contains(QLatin1String(kSandboxHostsVariable))) opts.unsetEnv << QLatin1String(kSandboxHostsVariable);

        Sandbox::ensureProtectedPlaceholders(opts);
        QString codexProblem;
        opts.codexDir = codexsandbox::prepare(sandboxAgentsBase(), {workspace.home, workspace.root}, Sandbox::codexMounts(), &codexProblem);
        // Not for a check beside a running agent (sandboxClaudeState), which
        // doesn't get agy's folder (Sandbox::withoutAgy).
        const agysandbox::Prepared agy = spec.sandboxClaudeState
            ? agysandbox::prepare(sandboxAgentsBase(), {workspace.home, workspace.root}, owner, Sandbox::agyMounts())
            : agysandbox::Prepared{};
        opts.agyDir = agy.folder;
        opts.agyLock = agy.lock;
        const groksandbox::Prepared grok = groksandbox::prepare(sandboxAgentsBase(), {workspace.home, workspace.root});
        opts.grokDir = grok.folder;
        opts.grokStandIns = groksandbox::standInFolder(sandboxAgentsBase());
        args = Sandbox::buildArgs(program, args, opts);
        program = Sandbox::bwrapPath();
        out.sandboxArgs = args;

        struct stat st {};
        out.scopedToSelf = ::stat(QFile::encodeName(program).constData(), &st) == 0 && !(st.st_mode & S_ISUID);
        out.sandboxRoot = Sandbox::mountsWorkspace(opts.workspaceRoot) ? opts.workspaceRoot : QString();
        // Before anything runs in it.
        const bool recorded = gitguard::recordSandbox(out.sandboxRoot);
        out.sandboxGitCommonDir = out.sandboxRoot.isEmpty() ? QString() : opts.gitCommonDir;
        out.sandboxGitConfigProtected =
            isGitConfigProtected(out.sandboxRoot, out.sandboxGitCommonDir, out.sandboxArgs);

        env << QStringLiteral("CORTLAND_SANDBOX=1")
            << QStringLiteral("CORTLAND_SANDBOX_ROOT=") + out.sandboxRoot
            << QStringLiteral("CORTLAND_APPROVAL_MODE_FILE=") + stateBase + QStringLiteral("/approval-mode-sandbox");

        QStringList notices;
        if (!recorded)
            notices << QStringLiteral("Cortland couldn't save that a sandboxed agent works in this folder (%1), so once Cortland "
                                      "restarts, git filters the agent sets up here can run outside the sandbox.")
                           .arg(gitguard::recordFile());
        if (!hostProblems.isEmpty())
            notices << QStringLiteral("In allow_hosts in config.toml, these allow nothing: %1.")
                           .arg(hostProblems.join(QStringLiteral("; ")));
        if (out.sandboxRoot.isEmpty()) {
            notices << QStringLiteral(
                "Sandboxed with an empty home: your home folder can't be a sandbox's workspace. Open the "
                "pane in a project folder to work on its files.");
        }
        if (opts.sessionsDir.isEmpty()) {
            notices << QStringLiteral(
                "A conversation that Claude Code or Pi starts in another folder than this one won't be kept: %1 "
                "can't be written.")
                           .arg(sandboxSessionsBase());
        }
        if (!codexProblem.isEmpty()) notices << codexProblem;
        if (!agy.notice.isEmpty()) notices << agy.notice;
        if (!grok.notice.isEmpty()) notices << grok.notice;
        if (const auto expires = codexsandbox::loginExpiry(codexsandbox::savedLogin(home));
            !opts.codexDir.isEmpty() && expires && *expires <= QDateTime::currentSecsSinceEpoch()) {
            notices << QStringLiteral(
                "Codex's login has expired. Cortland tries to renew it; if Codex still asks you to sign in, do that "
                "in an ordinary pane, as a sign-in inside a sandbox isn't kept.");
        }
        if (!claudeStateProblem.isEmpty()) {
            notices << QStringLiteral(
                "Claude Code starts here without your settings from ~/.claude.json, which couldn't be used (%1).")
                           .arg(claudeStateProblem);
        }
        if (opts.allowNetwork && !opts.listed && !(out.scopedToSelf && Pty::canScopeToSelf())) {
            notices << QStringLiteral(
                "This kernel can't keep the sandbox from abstract sockets outside it, such as X11's (that needs "
                "Linux 6.12 or later, and bwrap without setuid). An offline sandboxed pane is fully isolated.");
        }
        if (!notices.isEmpty()) out.notice = notices.join(QLatin1Char(' '));
    }

    out.ok = true;
    out.program = program;
    out.args = args;
    out.workingDirectory = dir;
    out.env = env;
    out.mergedEnv = Pty::buildEnvironment(baseEnv, env);
    return out;
}

} // namespace panelaunch
