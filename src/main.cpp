// Cortland: a terminal built for AI agents.

#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QFile>
#include <QClipboard>
#include <QDesktopServices>
#include <QGuiApplication>
#include <QIcon>
#include <QLoggingCategory>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSocketNotifier>
#include <QSysInfo>
#include <QUrl>
#include <QtConcurrent>
#include <QtQml>
#include <QtGui/private/qhighdpiscaling_p.h>
#include <QResizeEvent>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <memory>
#include <unistd.h>

#include "agysandbox.h"
#include "groksandbox.h"
#include "panelaunch.h"
#include "agentinstaller.h"
#include "approvals.h"
#include "automation.h"
#include "changesmodel.h"
#include "config.h"
#include "pathutil.h"
#include "daemoncontrolclient.h"
#include "multiwindow.h"
#include "sizeclaim.h"
#include "daemonpty.h"
#include "remoteinstaller.h"
#include "remotetransport.h"
#include "remoteworkspacebackend.h"
#include "desktop.h"
#include "diagnostics.h"
#include "doctor.h"
#include "droppaths.h"
#include "editor/editordocument.h"
#include "editor/linegutter.h"
#include "filetreemodel.h"
#include "integrations.h"
#include "gitpanelmodel.h"
#include "changesselection.h"
#include "github.h"
#include "verify.h"
#include "proofcard.h"
#include "prooffiles.h"
#include "gitbranch.h"
#include "riskcenter.h"
#include "sandbox.h"
#include "handoffcoordinator.h"
#include "searchmodel.h"
#include "sessionrecall.h"
#include "sessionrecallmodel.h"
#include "ipcserver.h"
#include "notifier.h"
#include "palette.h"
#include "queuemodel.h"
#include "queuepictures.h"
#include "markdowntext.h"
#include "panelayout.h"
#include "scriptrunner.h"
#include "sessionstore.h"
#include "singleinstance.h"
#include "shellintegration.h"
#include "portableruntime.h"
#include "terminalview.h"
#include "theme.h"
#include "translator.h"
#include "turncoordinator.h"
#include "turnsnapshots.h"
#include "windowstate.h"
#include "worktrees.h"

// One word, owner-only, replaced atomically; never through a symlink.
// `name` is approval-mode, or approval-mode-sandbox for sandboxed panes.
static void writeApprovalModeFile(const QString& mode, const QString& name = QStringLiteral("approval-mode")) {
    const QString path = QDir::homePath() + "/.config/cortland/" + name;
    QFile existing(path);
    if (!QFileInfo(path).isSymLink() && existing.open(QIODevice::ReadOnly) &&
        existing.readAll().trimmed() == mode.toUtf8())
        return;
    existing.close();
    if (QFileInfo(path).isSymLink()) QFile::remove(path);
    QDir().mkpath(QFileInfo(path).absolutePath());
    // The sandbox's is mounted into sandboxed panes on its own (never its
    // folder, which holds the control socket: Sandbox::buildArgs), so it's
    // rewritten in place: a new file would leave a pane started before the
    // change reading the old one. A read in between finds it empty and falls
    // back to ask.
    if (name == QLatin1String("approval-mode-sandbox") && QFileInfo(path).isFile()) {
        const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0) {
            const QByteArray line = mode.toUtf8() + "\n";
            const bool ok = ::fchmod(fd, 0600) == 0 && ::write(fd, line.constData(), size_t(line.size())) == line.size();
            ::close(fd);
            if (ok) return;
        }
    }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return;
    f.write(mode.toUtf8() + "\n");
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    f.commit();
}

namespace {

int g_sigPipe[2] = {-1, -1};

void handleQuitSignal(int) {
    const char b = 1;
    [[maybe_unused]] const ssize_t ignored = ::write(g_sigPipe[1], &b, 1);
}

} // namespace

int main(int argc, char* argv[]) {
    // Before anything starts a process: the AppImage runtime's variables
    // must not reach the shells in panes.
    portableruntime::captureEnvironment();
    // `cortland doctor`, exactly: a read-only report (doctor.h), before any
    // GUI so it runs with no display, no window and no daemon started.
    // `cortland -e doctor` still runs a program named doctor in a pane.
    if (argc == 2 && std::strcmp(argv[1], "doctor") == 0) {
        QCoreApplication doctorApp(argc, argv);
        doctorApp.setApplicationName("cortland");
        doctorApp.setApplicationVersion(doctor::kAppVersion);
        return doctor::runCommand();
    }
    // `cortland --version`, likewise: over SSH there's no display to start on.
    if (argc == 2 && (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-v") == 0)) {
        printf("cortland %s\n", doctor::kAppVersion);
        return 0;
    }
    // GTK's accessibility bridge, loaded with the desktop's platform theme,
    // warns on every launch when no accessibility bus is running. Off while Qt
    // starts, then removed again so pane shells inherit a normal environment.
    const bool hadNoAtBridge = qEnvironmentVariableIsSet("NO_AT_BRIDGE");
    if (!hadNoAtBridge) qputenv("NO_AT_BRIDGE", "1");
    QGuiApplication app(argc, argv);
    if (!hadNoAtBridge) qunsetenv("NO_AT_BRIDGE");
    // The portal refuses a second app-ID registration for this connection;
    // nothing depends on it, so the warning is just noise.
    QLoggingCategory::setFilterRules(QStringLiteral("qt.qpa.services.warning=false"));
    app.setApplicationName("cortland");
    app.setApplicationVersion(doctor::kAppVersion);

    // Matches the window to cortland.desktop, so the compositor (Wayland
    // app_id) and the launcher pick up the installed icon.
    app.setDesktopFileName("cortland");
    // Falls back to the bundled copy when running an uninstalled build.
    app.setWindowIcon(QIcon::fromTheme("cortland", QIcon(":/cortland.png")));

    QQuickStyle::setStyle("Material");

    QCommandLineParser parser;
    parser.setApplicationDescription("A terminal built for AI agents.");
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption execOpt({"e", "exec"}, "Run COMMAND in the first pane instead of the shell.", "command");
    QCommandLineOption dirOpt({"d", "working-directory"}, "Start the first pane in DIR.", "dir");
    QCommandLineOption scriptOpt("script", "Drive the window with a test script (developer option).", "file");
    QCommandLineOption hooksOpt("install-agent-hooks",
                                "Install Cortland's hooks for each agent CLI found (claude, codex, pi, agy, grok), then exit.");
    QCommandLineOption remoteOpt("remote",
                                 "Connect this window to a remote cortlandd host (config name, SSH alias, or user@host).",
                                 "host");
    QCommandLineOption uninstallOpt("uninstall",
                                    "Remove Cortland-managed cortlandd (~/.local/share/cortland/remote/) from --remote HOST, then exit.");
    QCommandLineOption takeoverOpt("takeover",
                                   "Take over sessions if another Cortland window is already attached.");
    QCommandLineOption alongsideOpt("alongside",
                                    "Attach alongside another Cortland window already attached to cortlandd, sharing its sessions.");
    parser.addOptions({execOpt, dirOpt, scriptOpt, hooksOpt, remoteOpt, uninstallOpt, takeoverOpt, alongsideOpt});

    // `cortland -e prog arg1 -x arg2`, as xdg-terminal-exec calls it:
    // everything after -e is the command, never Cortland's own options, so
    // split the arguments there before parsing.
    QStringList ours = app.arguments();
    QStringList commandParts;
    for (int i = 1; i < ours.size(); ++i) {
        if (ours[i] == "-e" || ours[i] == "--exec") {
            commandParts = ours.mid(i + 1);
            ours = ours.mid(0, i);
            break;
        }
    }
    parser.process(ours);
    QString command;
    if (commandParts.size() == 1) {
        command = commandParts.first();  // one string: a shell command line
    } else {
        for (QString& part : commandParts) part = "'" + part.replace("'", "'\\''") + "'";
        command = commandParts.join(' ');
    }
    if (command.isEmpty() && parser.isSet(execOpt)) command = parser.value(execOpt);  // --exec=CMD

    AgentInstaller agentInstaller;
    // From the AppImage or its extracted tree: stage the stable runtime and
    // put the helpers (cortland-ctl, the hooks) in ~/.local/bin, where a
    // package would have put them in /usr/bin.
    if (portableruntime::active()) {
        if (!agentInstaller.installHelpers())
            fprintf(stderr, "cortland: %s\n", qPrintable(agentInstaller.lastError()));
        QObject::connect(&app, &QCoreApplication::aboutToQuit, [] { portableruntime::pruneUnused(); });
    }
    if (parser.isSet(hooksOpt)) {
        int failures = 0;
        for (const QString& agent : AgentInstaller::agentIds()) {
            if (!agentInstaller.detected(agent)) {
                // Never launched: the CLI is here, its settings folder isn't yet.
                if (agentInstaller.onPath(agent))
                    printf("%s: not detected, skipped (%s is on PATH but %s doesn't exist yet: run it once)\n",
                           qPrintable(agent), qPrintable(AgentInstaller::command(agent)),
                           qPrintable(AgentInstaller::configDirectory(agent)));
                else
                    printf("%s: not detected, skipped\n", qPrintable(agent));
                continue;
            }
            const bool ok = agentInstaller.install(agent);
            printf("%s: %s\n", qPrintable(agent), ok ? "installed" : qPrintable(agentInstaller.lastError()));
            if (!ok) ++failures;
        }
        return failures ? 1 : 0;
    }
    const QString remoteTarget = parser.value(remoteOpt).trimmed();
    const bool isRemote = !remoteTarget.isEmpty();

    // One-step CLI uninstall: `cortland --remote <host> --uninstall`.
    if (parser.isSet(uninstallOpt)) {
        if (!isRemote) {
            fprintf(stderr, "cortland: --uninstall requires --remote <host>\n");
            return 1;
        }
        Config cliConfig(qEnvironmentVariable("CORTLAND_CONFIG_FILE"));
        const RemoteHostSpec spec = RemoteTransport::resolveHost(remoteTarget, cliConfig.remoteHosts());
        RemoteInstaller installer(&cliConfig);
        RemoteInstaller::ActionResult res = installer.uninstall(spec, /*forceStopSessions=*/false);
        if (res.needsConfirmation) {
            fprintf(stderr, "%s\n", qPrintable(res.message));
            if (!::isatty(STDIN_FILENO)) {
                fprintf(stderr, "cortland: refusing to stop running sessions without an interactive terminal\n");
                return 1;
            }
            fprintf(stderr, "Stop these sessions and remove ~/.local/share/cortland/remote/? [y/N] ");
            fflush(stderr);
            char buf[64] = {};
            if (!std::fgets(buf, sizeof(buf), stdin)) {
                fprintf(stderr, "Cancelled.\n");
                return 1;
            }
            const QString ans = QString::fromLocal8Bit(buf).trimmed().toLower();
            if (ans != QLatin1String("y") && ans != QLatin1String("yes")) {
                fprintf(stderr, "Cancelled.\n");
                return 1;
            }
            res = installer.uninstall(spec, /*forceStopSessions=*/true);
        }
        if (!res.ok) {
            fprintf(stderr, "cortland: %s\n", qPrintable(res.error));
            return 1;
        }
        printf("%s\n", qPrintable(res.message));
        return 0;
    }
    QString remoteInstanceSock;
    if (isRemote) {
        const QString xdg = qEnvironmentVariable("XDG_RUNTIME_DIR");
        const QString base = xdg.isEmpty() ? QStringLiteral("/tmp/cortland-%1").arg(quint64(::getuid()))
                                           : (xdg + QStringLiteral("/cortland"));
        const QByteArray hash =
            QCryptographicHash::hash(remoteTarget.toUtf8(), QCryptographicHash::Sha256).toHex().left(12);
        remoteInstanceSock = QDir::cleanPath(base + QStringLiteral("/remote-%1.sock").arg(QString::fromLatin1(hash)));
    }

    // One Cortland per socket: with one already running (or starting up), this
    // launch forwards a new tab and exits (singleinstance.h). Scripted runs
    // always stand alone in their own temp socket dir. Remote windows use a
    // per-host lock/socket so each remote host gets its own single window.
    singleinstance::InstanceLock instanceLock;
    if (!parser.isSet(scriptOpt)) {
        const QString path = isRemote
                                 ? remoteInstanceSock
                                 : (qEnvironmentVariableIsSet("CORTLAND_SOCKET_PATH")
                                        ? qEnvironmentVariable("CORTLAND_SOCKET_PATH")
                                        : QDir::homePath() + "/.config/cortland/cortland.sock");
        switch (singleinstance::acquireOrForward(path, parser.value(dirOpt), command, instanceLock)) {
        case singleinstance::Result::Forwarded: return 0;
        case singleinstance::Result::Refused: return 1;
        case singleinstance::Result::NotRunning: break;
        }
    }
    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    shellintegration::install();
    // Tests point these at temporary files so they never touch the real ones.
    // No config.toml yet (Config writes one now) is a first run: Main.qml
    // offers its setup (Onboarding.qml).
    const QString configFile = qEnvironmentVariable("CORTLAND_CONFIG_FILE");
    const bool firstRun = !QFileInfo::exists(configFile.isEmpty() ? pathutil::configPath() : configFile);
    Config config(configFile);
    // At launch, bring existing integrations up to this build (never create one)
    // and keep optional skills in sync with [skills] in config.toml.
    // CORTLAND_SKIP_AGENT_REFRESH=1: test runs with the real HOME write nothing under ~/.claude.
    if (!parser.isSet(scriptOpt) && !isRemote && qgetenv("CORTLAND_SKIP_AGENT_REFRESH") != "1") {
        agentInstaller.setDelegateSkillEnabled(config.skillsDelegate());
        agentInstaller.setSecondOpinionSkillEnabled(config.skillsSecondOpinion());
        agentInstaller.refresh();
        QObject::connect(&config, &Config::changed, &agentInstaller, [&] {
            if (agentInstaller.delegateSkillEnabled() != config.skillsDelegate())
                agentInstaller.setDelegateSkillEnabled(config.skillsDelegate());
            if (agentInstaller.secondOpinionSkillEnabled() != config.skillsSecondOpinion())
                agentInstaller.setSecondOpinionSkillEnabled(config.skillsSecondOpinion());
        });
    }
    // Pasted and dropped images older than a day go, so they never pile up.
    (void)QtConcurrent::run([] { droppaths::pruneOld(); });
    // `[window] ui_scale` scales the whole window through Qt's own high-DPI
    // factor, on top of Hyprland's; the terminal divides it back out of its
    // font size and padding (PaneGrid.qml). Live: windows re-layout at the
    // new size when it changes.
    qreal appliedScale = 0;
    auto applyScale = [&config, &last = appliedScale] {
        const qreal scale = config.uiScale();
        if (qFuzzyCompare(scale, last)) return;
        const qreal previous = last > 0 ? last : scale;
        last = scale;
        QHighDpiScaling::setGlobalFactor(scale);
        // The window keeps its size on screen and its logical size changes,
        // which Qt doesn't announce: a resize event makes the panes re-lay
        // out to fill it.
        if (qFuzzyCompare(previous, scale)) return;
        for (QWindow* w : QGuiApplication::topLevelWindows()) {
            if (!w->isVisible()) continue;
            QResizeEvent resize(w->size(), (QSizeF(w->size()) * scale / previous).toSize());
            QCoreApplication::sendEvent(w, &resize);
            w->requestUpdate();
        }
    };
    QObject::connect(&config, &Config::changed, &config, applyScale);
    applyScale();
    PaneLayout paneLayout;
    SessionStore session(qEnvironmentVariable("CORTLAND_SESSION_FILE"));
    WindowState windowState;

    // The control socket. CORTLAND_SOCKET_PATH (normally only read by
    // clients) moves it too, so a test instance never takes over the real one.
    // A pane hands that variable to everything it runs, real path included,
    // so a scripted run started from a pane gets a private socket unless it
    // was given one of its own; otherwise it would take over the running
    // app's socket and delete it on quit.
    // Automation keeps plain pointers to these two, and the control sockets
    // below hand it requests until they close, so both are declared first
    // and destroyed after it and the sockets.
    // Titles for the Agents panel's rows (sessionrecall::LiveTitleQueue).
    sessionrecall::LiveTitleQueue liveTitles;
    ApprovalDesk desk;
    Automation automation;
    QString socketPath = qEnvironmentVariable("CORTLAND_SOCKET_PATH");
    std::optional<QTemporaryDir> scriptSocketDir;
    // (Paths compared as text: QFileInfo's == counts any two missing files
    // as equal, which sent every scripted run to the private socket.)
    const auto absolute = [](const QString& p) { return QDir::cleanPath(QFileInfo(p).absoluteFilePath()); };
    if (parser.isSet(scriptOpt)
        && (socketPath.isEmpty() || absolute(socketPath) == absolute(QDir::homePath() + "/.config/cortland/cortland.sock"))) {
        scriptSocketDir.emplace(QDir::tempPath() + "/cortland-script-XXXXXX");
        socketPath = scriptSocketDir->filePath("cortland.sock");
    }
    const QString resolvedControlSock =
        socketPath.isEmpty() ? cortlandd::defaultControlSocketPath(QString()) : socketPath;
    if (!isRemote) Automation::setSocketPath(resolvedControlSock);
    // The queue panel asks cortlandd on the control socket (docs/queue.md).
    if (!isRemote) QueueModel::setSocketPath(resolvedControlSock);
    const QString daemonSock = cortlandd::resolveSocketPath(resolvedControlSock);
    if (!isRemote) {
        DaemonPty::setSocketPathOverride(daemonSock);
        DaemonPty::setControlSocketPathOverride(resolvedControlSock);
        // Beside the cortlandd the panes run in, which outlives this window.
        Sandbox::setNetHelperFolder([] {
            const QString daemon = DaemonPty::daemonBinaryPath();
            return daemon.isEmpty() ? QString() : QFileInfo(daemon).path();
        });
    }

    std::unique_ptr<RemoteTransport> remoteTransport;
    RemoteHostSpec remoteSpec;
    bool remoteIsManaged = false;
    QString remotePathNotice;
    bool remotePendingConsent = false;
    RemoteHelper::ConsentInfo remoteConsentInfo;

    if (isRemote) {
        remoteSpec = RemoteTransport::resolveHost(remoteTarget, config.remoteHosts());
        if (remoteSpec.transport != QLatin1String("command")) {
            RemoteInstaller installer(&config);
            const RemoteInstaller::ProbeResult pr =
                installer.probe(remoteSpec, app.applicationVersion(), cortlandd::buildId());
            if (pr.status == RemoteInstaller::ProbeStatus::Error) {
                cortlandd::logMessage(QStringLiteral("cortland"),
                                      QStringLiteral("remote probe of %1 failed: %2").arg(remoteTarget, pr.error));
                fprintf(stderr, "cortland: failed to connect to remote host '%s': %s\n", qPrintable(remoteTarget),
                        qPrintable(pr.error));
                return 1;
            }
            remoteIsManaged = pr.isManaged;
            remotePathNotice = pr.pathNotice;
            if (pr.status == RemoteInstaller::ProbeStatus::UsePath || pr.status == RemoteInstaller::ProbeStatus::Ready) {
                if (!pr.remoteBin.isEmpty()) remoteSpec.remoteBin = pr.remoteBin;
            } else {
                // NeedsInstall or NeedsUpdate: open the window in consent mode
                // (never upload or write anything before the user agrees).
                remotePendingConsent = true;
                remoteConsentInfo.spec = remoteSpec;
                remoteConsentInfo.existingRemoteBin = pr.remoteBin;
                remoteConsentInfo.remoteVersion =
                    pr.remoteVersion.isEmpty() ? pr.remoteBuildId : pr.remoteVersion;
                remoteConsentInfo.localVersion = app.applicationVersion();
                // Same version, different build: name the builds, or the
                // dialog reads "has 0.1.0; this Cortland is 0.1.0".
                if (remoteConsentInfo.remoteVersion == remoteConsentInfo.localVersion &&
                    !pr.remoteBuildId.isEmpty() && pr.remoteBuildId != cortlandd::buildId()) {
                    remoteConsentInfo.remoteVersion = QStringLiteral("build %1").arg(pr.remoteBuildId);
                    remoteConsentInfo.localVersion = QStringLiteral("build %1").arg(cortlandd::buildId());
                }
                remoteConsentInfo.tarballOk = pr.tarball.ok;
                remoteConsentInfo.tarballError = pr.tarball.error;
                remoteConsentInfo.tarballOfficial = pr.tarball.official;
                remoteConsentInfo.tarballArch = pr.tarball.arch;
                remoteConsentInfo.tarballVersion = pr.tarball.version;
                remoteConsentInfo.tarballBuildId = pr.tarball.buildId;
                remoteConsentInfo.tarballFile = pr.tarball.fileName;
                remoteConsentInfo.tarballSha256 = pr.tarball.pinnedSha256;
                remoteConsentInfo.tarballLocalPath = pr.tarball.localPath;
                remoteConsentInfo.tarballDownloadUrl = pr.tarball.downloadUrl;
                remoteConsentInfo.tarballSource = pr.tarball.sourceDisplay;
                remoteConsentInfo.tarballRemotePath = pr.tarball.remoteInstallDir;
                remoteConsentInfo.tarballDownloadBytes = pr.tarball.downloadBytes;
                remoteConsentInfo.tarballUnpackedBytes = pr.tarball.unpackedBytes;
                remoteConsentInfo.tarballSize = RemoteInstaller::formatSize(pr.tarball.downloadBytes);
                remoteConsentInfo.manualInstructions =
                    RemoteInstaller::manualInstallInstructions(remoteSpec.name.isEmpty() ? remoteSpec.host : remoteSpec.name,
                                                               pr.tarball);
                if (pr.status == RemoteInstaller::ProbeStatus::NeedsInstall) {
                    remoteConsentInfo.mode = QStringLiteral("install");
                } else {
                    remoteConsentInfo.mode =
                        remoteSpec.alwaysUpdate ? QStringLiteral("auto_update") : QStringLiteral("update");
                }
            }
        }
        if (!remotePendingConsent) {
            remoteTransport = std::make_unique<RemoteTransport>(remoteSpec);
            QString remoteErr;
            if (!remoteTransport->start(10000, &remoteErr)) {
                cortlandd::logMessage(QStringLiteral("cortland"),
                                      QStringLiteral("remote connect to %1 failed: %2").arg(remoteTarget, remoteErr));
                fprintf(stderr, "cortland: failed to connect to remote host '%s': %s\n", qPrintable(remoteTarget),
                        qPrintable(remoteErr));
                return 1;
            }
            DaemonPty::setRemoteTransport(remoteTransport.get());
        }
    }

    // Try attaching to cortlandd's window control channel (Milestone 2): when
    // cortlandd owns the control socket, the GUI acts as a client of daemon
    // state and does not bind IpcServer in-process. If cortlandd is unavailable,
    // an incompatible protocol, or Step-1 v2 (rejects WindowAttach), fall back cleanly to
    // binding IpcServer in-process (local mode only — never in remote mode).
    DaemonControlClient daemonControl;
    daemonControl.setWindowLabel(DaemonControlClient::defaultWindowLabel(isRemote));
    automation.setLinkOpener([](const QUrl& url) { return QDesktopServices::openUrl(url); });
    if (isRemote) {
        const QString host = remoteSpec.name.isEmpty() ? remoteSpec.host : remoteSpec.name;
        automation.setRemoteHost(host.isEmpty() ? remoteTarget : host);
    }
    const QString localHost = QSysInfo::machineHostName().trimmed();
    daemonControl.setTargetName(isRemote ? (remoteSpec.name.isEmpty() ? remoteSpec.host : remoteSpec.name)
                                         : (localHost.isEmpty() ? QStringLiteral("this machine") : localHost));
    if (!isRemote) {
        daemonControl.setInitialTasksProvider([&automation] { return automation.exportTasksState(); });
    } else {
        daemonControl.setApprovalMode(
            ApprovalDesk::effectiveMode(config.approvalMode(), desk.sessionAutoApprove()),
            ApprovalDesk::effectiveMode(config.approvalMode(), desk.sessionAutoApprove(), config.sandboxAutoApprove()));
    }
    // Step 4c: the other windows attached to this cortlandd, sessions they
    // opened, and which window sizes each shared session.
    MultiWindowState multiWindow;
    multiWindow.setOpenHereCheck([&automation](const QString& sid) {
        for (TerminalView* v : automation.panes()) {
            if (v && v->daemonSessionId() == sid) return true;
        }
        return false;
    });
    auto applySessionSize = [&multiWindow](TerminalView* v) {
        if (!v) return;
        const auto size = multiWindow.foreignSize(v->daemonSessionId());
        if (size)
            v->setSizeOverride(size->cols, size->rows, MultiWindowState::sizeBadgeText(*size));
        else
            v->clearSizeOverride();
    };
    auto applySessionSizeFor = [&](const QString& sid) {
        for (TerminalView* v : automation.panes()) {
            if (v && v->daemonSessionId() == sid) applySessionSize(v);
        }
    };
    // After every (re)attach: sizes are learned again from session_size.
    auto resetMultiWindow = [&] {
        multiWindow.forgetSizes();
        multiWindow.setSelf(daemonControl.windowId(), daemonControl.windowLabel());
        multiWindow.applySnapshot(daemonControl.snapshot());
        for (TerminalView* v : automation.panes()) {
            if (v) v->clearSizeOverride();
        }
    };
    QObject::connect(&automation, &Automation::paneRegistered, &multiWindow, [&, applySessionSize](TerminalView* view) {
        QObject::connect(view, &TerminalView::daemonSessionIdChanged, &multiWindow, [&multiWindow, view, applySessionSize] {
            applySessionSize(view);
            multiWindow.refreshOpenedElsewhere();
        });
        sizeclaim::claimWhenAttached(view, &daemonControl,
                                     {[] { return QGuiApplication::applicationState() == Qt::ApplicationActive; },
                                      [&automation] { return automation.property("currentPaneId").toString(); },
                                      [&daemonControl](const QString& paneId) {
                                          if (!daemonControl.isAttached()) return;
                                          daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("focus")},
                                                                          {QStringLiteral("paneId"), paneId}});
                                      }});
        applySessionSize(view);
    });
    std::unique_ptr<IpcServer> localServer;
    std::unique_ptr<IpcServer> localSandboxServer;
    std::unique_ptr<IpcServer> remoteRaiseServer;

    if (isRemote && !remoteInstanceSock.isEmpty() && !parser.isSet(scriptOpt)) {
        remoteRaiseServer = std::make_unique<IpcServer>(remoteInstanceSock);
        QObject::connect(remoteRaiseServer.get(), &IpcServer::request, &automation,
                         [&automation](IpcConnection* conn, const QByteArray& raw) {
                             const QJsonObject obj = QJsonDocument::fromJson(raw).object();
                             if (obj.value(QStringLiteral("action")).toString() != QLatin1String("new_tab")) {
                                 conn->reply({{QStringLiteral("ok"), false},
                                              {QStringLiteral("error"),
                                               QStringLiteral("only new_tab is accepted on remote window socket")}});
                                 return;
                             }
                             automation.handle(conn, raw);
                         });
        remoteRaiseServer->listen();
    }

    const QVariantMap daemonCheck =
        remotePendingConsent ? QVariantMap{} : session.checkDaemonOnStartup(isRemote ? QString() : daemonSock);
    if (!isRemote && daemonCheck.value(QStringLiteral("upgraded")).toBool()) {
        // Keep cortland-api on the same build when cortlandd upgrades; try-restart
        // is a no-op when the user service is not running.
        QProcess::startDetached(QStringLiteral("systemctl"),
                                {QStringLiteral("--user"), QStringLiteral("try-restart"),
                                 QStringLiteral("cortland-api.service")});
    }
    bool daemonOwnsControl = false;
    const bool cliTakeover = parser.isSet(takeoverOpt);
    // Step 4b: side-by-side attach without a prompt (the Attach alongside /
    // Take over prompt is Step 4c). --takeover wins when both are given.
    daemonControl.setMultiAttach(parser.isSet(alongsideOpt) && !cliTakeover);
    if (!remotePendingConsent && !daemonCheck.value(QStringLiteral("versionMismatch")).toBool()) {
        if (!isRemote) DaemonPty::ensureDaemonRunning(daemonSock);
        daemonOwnsControl = daemonControl.attach(isRemote ? QString() : daemonSock,
                                                 isRemote ? QString() : resolvedControlSock,
                                                 desk.sessionAutoApprove(), isRemote ? 5000 : 1000, cliTakeover);
        if (daemonOwnsControl) {
            DaemonPty::setDefaultWindowToken(daemonControl.windowToken());
        } else {
            if (daemonControl.alreadyAttached()) {
                cortlandd::logMessage(QStringLiteral("cortland"),
                                      QStringLiteral("another Cortland window is already attached (%1); prompting for takeover")
                                          .arg(daemonControl.conflictWindowLabel()));
                daemonControl.setPendingTakeover(true);
            } else if (!isRemote && daemonControl.timedOut() && DaemonControlClient::isControlSocketAlive(resolvedControlSock)) {
                cortlandd::logMessage(
                    QStringLiteral("cortland"),
                    QStringLiteral("WindowAttach timed out against live cortlandd; retrying in background"));
                daemonOwnsControl = true;
                daemonControl.startBackgroundAttach(daemonSock, resolvedControlSock, desk.sessionAutoApprove());
            } else {
                cortlandd::logMessage(QStringLiteral("cortland"),
                                      QStringLiteral("%1 (%2)")
                                          .arg(isRemote ? QStringLiteral("remote WindowAttach failed")
                                                        : QStringLiteral("falling back to in-process control socket"),
                                               daemonControl.lastError()));
            }
        }
    }

    auto startLocalIpc = [&] {
        if (isRemote || localServer) return;
        desk.setRemoteMode(false);
        desk.setRemoteResolver(nullptr);
        localServer = std::make_unique<IpcServer>(resolvedControlSock);
        QObject::connect(localServer.get(), &IpcServer::request, &automation, &Automation::handle);
        localServer->listen();
        // Sandboxed panes get this one, mounted where the real socket would be;
        // what arrives on it is limited to the pane's own sandbox (Automation).
        localSandboxServer = std::make_unique<IpcServer>(Automation::sandboxSocketPath(), nullptr, true);
        QObject::connect(localSandboxServer.get(), &IpcServer::request, &automation, &Automation::handle);
        localSandboxServer->listen();
    };

    // Warnings about risky changes in agents' turns (riskcenter.h).
    RiskCenter riskCenter;
    riskCenter.setEnvironment({
        [&daemonControl](const QJsonObject& update) {
            if (!daemonControl.isAttached() || !daemonControl.hasCapability(QStringLiteral("risk_alarm"))) return false;
            daemonControl.sendWindowUpdate(update);
            return true;
        },
        [&automation](const QString& paneId) {
            TerminalView* v = automation.pane(paneId);
            return v && !v->daemonSessionId().isEmpty() ? v->daemonSessionId() : automation.headlessSession(paneId);
        },
        [&automation, isRemote](const QString& paneId) {
            return !isRemote && automation.pane(paneId) && !automation.checksElsewhere(paneId);
        },
        isRemote,
    });
    riskCenter.setEnabled(config.alarmEnabled());
    QObject::connect(&config, &Config::changed, &riskCenter, [&] { riskCenter.setEnabled(config.alarmEnabled()); });
    automation.setRiskSummary([&riskCenter](const QString& paneId) { return riskCenter.summary(paneId); });
    QObject::connect(&riskCenter, &RiskCenter::changed, &automation, &Automation::agentRowsChanged);

    bool daemonControlUiAttached = false;
    auto attachDaemonControlUi = [&] {
        if (daemonControlUiAttached) return;
        daemonControlUiAttached = true;
        desk.setRemoteMode(true);
        auto hydrateSnapshot = [&](const QJsonObject& snap) {
            DaemonPty::setDefaultWindowToken(daemonControl.windowToken());
            QVariantList approvals;
            for (const QJsonValue& v : snap.value(QStringLiteral("approvals")).toArray())
                approvals << v.toObject().toVariantMap();
            desk.setRemotePending(approvals);
            desk.setRemoteSessionAutoApprove(snap.value(QStringLiteral("sessionAutoApprove")).toBool(false));
            automation.applyDaemonSnapshot(snap);
            riskCenter.applySnapshot(snap);
            resetMultiWindow();
        };
        hydrateSnapshot(daemonControl.snapshot());

        desk.setRemoteResolver([&daemonControl](int id, bool accepted, const QString& remember) {
            daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_resolve")},
                                            {QStringLiteral("id"), id},
                                            {QStringLiteral("accepted"), accepted},
                                            {QStringLiteral("remember"), remember}});
            return true;
        });
        QObject::connect(&desk, &ApprovalDesk::sessionAutoApproveChanged, &daemonControl, [&] {
            daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("session_auto_approve")},
                                            {QStringLiteral("enabled"), desk.sessionAutoApprove()}});
        });
        QObject::connect(&daemonControl, &DaemonControlClient::reattached, &automation, hydrateSnapshot);
        // A restarted cortlandd forgot which queue folders it watched.
        QObject::connect(&daemonControl, &DaemonControlClient::reattached, QueueEvents::instance(),
                         [] { QueueEvents::instance()->notify(QString()); });
        QObject::connect(&daemonControl, &DaemonControlClient::disconnected, &automation, [&] {
            if (isRemote || daemonControl.alreadyAttached() || daemonControl.isDisplaced()) return;
            if (DaemonControlClient::isControlSocketAlive(resolvedControlSock)) {
                daemonControl.startBackgroundAttach(daemonSock, resolvedControlSock, desk.sessionAutoApprove());
                return;
            }
            cortlandd::logMessage(QStringLiteral("cortland"),
                                  QStringLiteral("lost connection to cortlandd; attempting restart"));
            daemonControl.startRestartAndReattach(2000);
        });
        QObject::connect(&daemonControl, &DaemonControlClient::restartFinished, &automation, [&](bool ok) {
            if (ok) {
                cortlandd::logMessage(QStringLiteral("cortland"),
                                      QStringLiteral("reattached to restarted cortlandd"));
                return;
            }
            if (daemonControl.alreadyAttached() || daemonControl.isDisplaced()) return;
            if (daemonControl.timedOut() && DaemonControlClient::isControlSocketAlive(resolvedControlSock)) {
                daemonControl.startBackgroundAttach(daemonSock, resolvedControlSock, desk.sessionAutoApprove());
                return;
            }
            cortlandd::logMessage(
                QStringLiteral("cortland"),
                QStringLiteral("cortlandd restart failed (%1); falling back to in-process control socket")
                    .arg(daemonControl.lastError()));
            startLocalIpc();
        });
        QObject::connect(&daemonControl, &DaemonControlClient::stateEvent, &automation, [&](const QJsonObject& ev) {
            const QString kind = ev.value(QStringLiteral("kind")).toString();
            if (kind == QLatin1String("approvals")) {
                QVariantList approvals;
                for (const QJsonValue& v : ev.value(QStringLiteral("approvals")).toArray())
                    approvals << v.toObject().toVariantMap();
                desk.setRemotePending(approvals);
                desk.setRemoteSessionAutoApprove(ev.value(QStringLiteral("sessionAutoApprove")).toBool(false));
                return;
            }
            if (kind == QLatin1String("diff")) {
                emit desk.decision(ev.value(QStringLiteral("id")).toInt(),
                                   ev.value(QStringLiteral("paneId")).toString(),
                                   ev.value(QStringLiteral("path")).toString(),
                                   ev.value(QStringLiteral("decision")).toString());
                return;
            }
            if (kind == QLatin1String("queue_merge_line")) {
                QueueEvents::instance()->notifyMergeLine(ev.value(QStringLiteral("root")).toString(), ev.toVariantMap());
                return;
            }
            if (kind == QLatin1String("queue_activity") && ev.contains(QStringLiteral("unit"))) {
                QueueEvents::instance()->notifyFix(ev.value(QStringLiteral("root")).toString(), ev.value(QStringLiteral("unit")).toString(),
                                                   ev.value(QStringLiteral("agent")).toObject());
                return;
            }
            if (kind == QLatin1String("queue_activity")) {
                QueueEvents::instance()->notifyDoing(ev.value(QStringLiteral("root")).toString(), ev.value(QStringLiteral("id")).toString(),
                                                     ev.value(QStringLiteral("doing")).toObject().toVariantMap());
                return;
            }
            if (kind == QLatin1String("queue")) {
                QueueEvents::instance()->notify(ev.value(QStringLiteral("root")).toString(),
                                                ev.value(QStringLiteral("renamed")).toArray().toVariantList());
                if (QJsonObject needs = ev.value(QStringLiteral("needs")).toObject(); !needs.isEmpty()) {
                    needs[QStringLiteral("root")] = ev.value(QStringLiteral("root"));
                    QueueEvents::instance()->notifyNeeds(needs.toVariantMap());
                }
                return;
            }
            const QString sizedSid = multiWindow.applyStateEvent(ev);
            if (!sizedSid.isEmpty()) applySessionSizeFor(sizedSid);
            // session_opened also reaches automation: a headless worker
            // (meta.headless) is listed in its Agents inbox.
            if (kind == QLatin1String("window_list") || kind == QLatin1String("session_size")) return;
            if (riskCenter.applyStateEvent(ev)) return;
            automation.applyDaemonStateEvent(ev);
        });
        QObject::connect(&daemonControl, &DaemonControlClient::disconnected, &riskCenter, &RiskCenter::disconnected);
        // The proof_run going belong to the connection that sent them: after a
        // reconnect cortlandd's request ids can start again from 1. A dropped
        // connection that comes back only emits reattached (before it reads a
        // frame); one that doesn't, disconnected.
        QObject::connect(&daemonControl, &DaemonControlClient::disconnected, &automation,
                         [&] { automation.dropProofForwards(); });
        QObject::connect(&daemonControl, &DaemonControlClient::reattached, &automation,
                         [&] { automation.dropProofForwards(); });
        QObject::connect(&daemonControl, &DaemonControlClient::forwardRequest, &automation,
                         [&](int reqId, bool restricted, qint64 peerPid, const QString& callerPane, const QJsonObject& req) {
                             // cortlandd's: a queue item's checks on its pinned
                             // base, run here where its own checks ran.
                             if (automation.forwardedBaseline(reqId, restricted, peerPid, req,
                                                              [&daemonControl](int id, const QJsonObject& resp) {
                                                                  daemonControl.sendForwardResponse(id, resp);
                                                              }))
                                 return;
                             // cortlandd's: a pane's proof commands, run here where
                             // its checks run so the two take turns (VerifyModel).
                             if (automation.forwardedProofRun(
                                     reqId, restricted, peerPid, req,
                                     [&daemonControl](int id, const QJsonObject& resp) {
                                         daemonControl.sendForwardResponse(id, resp);
                                     },
                                     [&daemonControl](const QJsonObject& update) {
                                         daemonControl.sendWindowUpdate(update);
                                     }))
                                 return;
                             auto* conn = new IpcConnection(
                                 [&daemonControl, reqId](const QJsonObject& resp) {
                                     daemonControl.sendForwardResponse(reqId, resp);
                                 },
                                 &automation);
                             conn->setRestricted(restricted);
                             conn->setPeerPid(peerPid);
                             conn->setForwardedPane(callerPane);
                             automation.handle(conn, QJsonDocument(req).toJson(QJsonDocument::Compact));
                         });
        QObject::connect(&automation, &Automation::currentPaneIdChanged, &daemonControl, [&] {
            daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("focus")},
                                            {QStringLiteral("paneId"), automation.property("currentPaneId").toString()}});
        });
        QObject::connect(&automation, &Automation::shellCommandFinished, &daemonControl, [&](const QString& sessionId) {
            daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("command_finished")},
                                            {QStringLiteral("sessionId"), sessionId}});
        });
        QObject::connect(&automation, &Automation::commandEvent, &daemonControl, [&](const QJsonObject& event) {
            daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("ipc_event")},
                                            {QStringLiteral("event"), event}});
        });
        QObject::connect(&automation, &Automation::paneRegistered, &daemonControl, [&](TerminalView* view) {
            auto pushMeta = [&daemonControl, view] {
                if (!view || view->daemonSessionId().isEmpty()) return;
                QJsonObject meta;
                if (!view->paneId().isEmpty()) meta[QStringLiteral("paneId")] = view->paneId();
                if (!view->tabId().isEmpty()) meta[QStringLiteral("tabId")] = view->tabId();
                if (!view->paneName().isEmpty()) meta[QStringLiteral("name")] = view->paneName();
                if (!view->title().isEmpty()) meta[QStringLiteral("title")] = view->title();
                if (!view->repoRoot().isEmpty()) meta[QStringLiteral("repoRoot")] = view->repoRoot();
                daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("pane_meta")},
                                                {QStringLiteral("sessionId"), view->daemonSessionId()},
                                                {QStringLiteral("paneId"), view->paneId()},
                                                {QStringLiteral("meta"), meta}});
            };
            QObject::connect(view, &TerminalView::daemonSessionIdChanged, &daemonControl, pushMeta);
            QObject::connect(view, &TerminalView::paneNameChanged, &daemonControl, pushMeta);
            QObject::connect(view, &TerminalView::titleChanged, &daemonControl, pushMeta);
            QObject::connect(view->agent(), &AgentStateDetector::stateChanged, &daemonControl,
                             [&daemonControl, view](AgentStateDetector::State s) {
                                 if (!view || view->daemonSessionId().isEmpty() || view->agent()->hookAuthoritative())
                                     return;
                                 daemonControl.sendWindowUpdate({
                                     {QStringLiteral("kind"), QStringLiteral("heuristic_state")},
                                     {QStringLiteral("sessionId"), view->daemonSessionId()},
                                     {QStringLiteral("paneId"), view->paneId()},
                                     {QStringLiteral("state"), AgentStateDetector::name(s)},
                                     {QStringLiteral("changedAtMs"), view->agent()->changedAt().toMSecsSinceEpoch()},
                                 });
                             });
            pushMeta();
        });
    };

    if (daemonOwnsControl) {
        attachDaemonControlUi();
    } else if (!remotePendingConsent && !daemonControl.pendingTakeover()) {
        startLocalIpc();
    }
    automation.setSessionTitles(&liveTitles);
    auto applyRates = [&] { automation.setRateOverrides(config.value("telemetry", "rates").toMap()); };
    QObject::connect(&config, &Config::changed, &automation, applyRates);
    applyRates();

    // Turn snapshots: each pane's working tree as its agent starts a turn,
    // for the changes pane's This turn / This session scopes and Rewind.
    TurnCoordinator turnCoordinator;
    automation.setTurnFiles([&turnCoordinator](const QString& paneId) { return turnCoordinator.turnFiles(paneId); });
    QObject::connect(&turnCoordinator, &TurnCoordinator::changedFilesChanged, &automation, &Automation::agentRowsChanged);
    automation.setDaemonRunsChecks([&daemonControl] {
        return daemonControl.isAttached() && daemonControl.hasCapability(QStringLiteral("headless_checks"));
    });
    automation.setDaemonRunsQueueChecks([&daemonControl] {
        return daemonControl.isAttached() && daemonControl.hasCapability(QStringLiteral("queue_checks"));
    });
    if (!isRemote) {
        QObject::connect(&automation, &Automation::paneRegistered, &turnCoordinator, [&turnCoordinator, &automation, &riskCenter](TerminalView* view) {
            const QString id = view->paneId();
            QObject::connect(view->agent(), &AgentStateDetector::stateChanged, &turnCoordinator,
                             [&turnCoordinator, &automation, view, id](AgentStateDetector::State state) {
                                 // Reopened during a turn: go on with it.
                                 if (QJsonObject turn = view->attachedTurn(); !turn.isEmpty() && !automation.checksElsewhere(id)) {
                                     turn[QStringLiteral("state")] = int(state);
                                     turn[QStringLiteral("directory")] = view->gitDirectory();
                                     turnCoordinator.restorePane(id, turn);
                                     return;
                                 }
                                 const QDateTime at = view->agent()->changedAt();
                                 turnCoordinator.agentStateChanged(id, turns::AgentState(int(state)),
                                                                   view->agent()->hookAuthoritative(),
                                                                   // Its snapshots run git out here.
                                                                   view->gitDirectory(),
                                                                   automation.turnBeganElsewhere(id, at) ? at : QDateTime());
                             });
            QObject::connect(view, &QObject::destroyed, &turnCoordinator,
                             [&turnCoordinator, id] { turnCoordinator.paneClosed(id); });
            QObject::connect(view, &QObject::destroyed, &riskCenter, [&riskCenter, &automation, id] {
                // Unless it goes on in another view (agent view, Keep as tab).
                QTimer::singleShot(0, &riskCenter, [&riskCenter, &automation, id] {
                    if (!automation.pane(id) && !automation.isHeadless(id)) riskCenter.paneClosed(id);
                });
            });
        });
        turnCoordinator.setScans([&automation, &riskCenter](const QString& paneId) {
            return riskCenter.enabled() && !automation.checksElsewhere(paneId);
        });
        QObject::connect(&turnCoordinator, &TurnCoordinator::snapshotFinished, &riskCenter,
                         [&turnCoordinator, &riskCenter](const QString& paneId, const QString& commit) {
                             if (!commit.isEmpty()) riskCenter.turnStarted(paneId, turnCoordinator.savePane(paneId));
                         });
        QObject::connect(&turnCoordinator, &TurnCoordinator::turnScanned, &riskCenter, &RiskCenter::turnScanned);
        QObject::connect(&automation, &Automation::turnReleased, &turnCoordinator, &TurnCoordinator::restoreBaseline);
    }

    automation.setApprovalDesk(&desk);
    auto applyApproval = [&] {
        const QVariantMap a = config.section("approval");
        const QString mode = ApprovalDesk::effectiveMode(config.approvalMode(), desk.sessionAutoApprove());
        approval::Policy policy;
        policy.global = approval::globalFor(mode);
        for (const QVariant& v : a.value("auto_allow").toList()) policy.autoAllow << v.toString();
        for (const QVariant& v : a.value("always_ask").toList()) policy.alwaysAsk << v.toString();
        policy.worktreeAutoApprove = a.value("worktree_auto_approve").toBool();
        policy.sandboxAutoApprove = config.sandboxAutoApprove();
        desk.setPolicy(policy);
        desk.setContextLines(config.value("diff", "context_lines", 3).toInt());
        // The shell wrappers and worker shims read the mode from this file
        // each time an agent starts (protocol §8.1). Sandboxed panes read
        // their own, raised to auto by [sandbox] auto_approve.
        const QString sandboxMode =
            ApprovalDesk::effectiveMode(config.approvalMode(), desk.sessionAutoApprove(), config.sandboxAutoApprove());
        if (!isRemote) {
            writeApprovalModeFile(mode);
            writeApprovalModeFile(sandboxMode, QStringLiteral("approval-mode-sandbox"));
        } else {
            daemonControl.setApprovalMode(mode, sandboxMode);
        }
    };
    QObject::connect(&config, &Config::changed, &desk, applyApproval);
    QObject::connect(&desk, &ApprovalDesk::sessionAutoApproveChanged, &desk, applyApproval);
    applyApproval();
    // A remote window picking a mode in Preferences is an explicit change: send
    // it even when it matches this window's stored mode, since the host may
    // enforce another window's choice (Step 4b, last explicit change wins).
    QObject::connect(&daemonControl, &DaemonControlClient::approvalModeRequested, &desk, [&](const QString& picked) {
        if (!isRemote) return;
        const QString mode = ApprovalDesk::effectiveMode(picked, desk.sessionAutoApprove());
        const QString sandboxMode =
            ApprovalDesk::effectiveMode(picked, desk.sessionAutoApprove(), config.sandboxAutoApprove());
        daemonControl.setApprovalMode(mode, sandboxMode, /*force=*/true);
    });
    // Requests still waiting when Cortland quits: accepted, except always_ask
    // paths, which are rejected.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &desk, &ApprovalDesk::drainAll);
    Notifier notifier(&automation, &config);
    notifier.setApprovalDesk(&desk);
    HandoffCoordinator handoffs(&automation);
    // CORTLAND_RECALL_HOME points Session Recall at another home's logs (tests).
    SessionRecallModel recall(qEnvironmentVariable("CORTLAND_RECALL_HOME"));
    recall.setWhyNot([&config](const sessionrecall::Record& r) {
        if (r.agent == sessionrecall::Agent::Agy)
            return agysandbox::whyNotOutside(panelaunch::sandboxAgentsBase(), QDir::homePath(), r.resumeId);
        // With [sandbox] enabled it opens in a sandboxed pane of its workspace.
        if (r.agent == sessionrecall::Agent::Grok && !config.sandboxEnabled())
            return groksandbox::whyNotOutside(panelaunch::sandboxAgentsBase(), QDir::homePath(), r.resumeId);
        return QString();
    });
    recall.setRunningPane([&automation](const QString& logPath) { return automation.paneRunningSession(logPath); });
    auto applyHandoff = [&] { handoffs.setConfiguredPrompt(config.value("handoff", "prompt").toString()); };
    QObject::connect(&config, &Config::changed, &handoffs, applyHandoff);
    applyHandoff();
    qmlRegisterType<TerminalView>("Cortland", 1, 0, "TerminalView");
    qmlRegisterType<ChangesModel>("Cortland", 1, 0, "ChangesModel");
    qmlRegisterType<QueueModel>("Cortland", 1, 0, "QueueModel");
    qmlRegisterType<QueueOverview>("Cortland", 1, 0, "QueueOverview");
    qmlRegisterType<QueueFolds>("Cortland", 1, 0, "QueueFolds");
    qmlRegisterType<MarkdownText>("Cortland", 1, 0, "MarkdownText");
    ChangesModel::setEnvironment({
        &turnCoordinator,
        [&automation](const QString& paneId) { return automation.pane(paneId) != nullptr; },
        [&automation](const QString& paneId, const QString& text) { return automation.sendToAgent(paneId, text); },
        [&automation] {
            QList<reviewcomments::AgentPane> out;
            for (const QVariant& v : automation.reviewAgentPanes()) {
                const QVariantMap m = v.toMap();
                out << reviewcomments::AgentPane{m.value("id").toString(), m.value("label").toString(),
                                                 m.value("directory").toString(), m.value("runsAgent").toBool(),
                                                 m.value("worktree").toString()};
            }
            return out;
        },
        [](const QString& text) { QGuiApplication::clipboard()->setText(text); },
    });
    QObject::connect(&automation, &Automation::agentStatesChanged, [] { ChangesModel::agentStatesChanged(); });
    // The built-in editor: Send Selection to Agent reaches the same panes.
    qmlRegisterType<EditorDocument>("Cortland", 1, 0, "EditorDocument");
    qmlRegisterType<LineGutter>("Cortland", 1, 0, "LineGutter");
    EditorDocument::setEnvironment({
        [&automation](const QString& paneId, const QString& text) { return automation.sendToAgent(paneId, text); },
        [&automation] {
            QList<reviewcomments::AgentPane> out;
            for (const QVariant& v : automation.reviewAgentPanes()) {
                const QVariantMap m = v.toMap();
                out << reviewcomments::AgentPane{m.value("id").toString(), m.value("label").toString(),
                                                 m.value("directory").toString(), m.value("runsAgent").toBool(),
                                                 m.value("worktree").toString()};
            }
            return out;
        },
        [](const QString& text) { QGuiApplication::clipboard()->setText(text); },
    });
    // Finished turns are always checked for changes: [changes]
    // show_on_agent_done = "off" only keeps the changes pane from opening
    // (Main.qml), and the project's checks (below) still run.
    turnCoordinator.setShowsFinishedTurns(true);

    // Per-project checks after a turn that changed files (verify.h).
    VerifyModel verifyModel;
    VerifyModel::Environment verifyEnv{
        [&config] { return config.section("verify"); },
        [&automation] {
            QHash<QString, QString> labels;
            for (const QVariant& v : automation.reviewAgentPanes()) {
                const QVariantMap m = v.toMap();
                labels.insert(m.value("id").toString(), m.value("label").toString());
            }
            QList<VerifyModel::PaneInfo> out;
            for (TerminalView* v : automation.panes()) {
                VerifyModel::PaneInfo p;
                p.id = v->paneId();
                p.directory = v->workingDirectory();
                p.root = v->repoRoot();
                p.sandboxed = v->sandboxed();
                p.sandboxRoot = v->sandboxRoot();
                p.sandboxArgs = v->checkSandboxArgs();
                p.runsAgent = v->running() && v->agentState() != "idle" && !v->agent()->heuristicReady();
                p.label = labels.value(p.id);
                out << p;
            }
            return out;
        },
        [&automation](const QString& paneId, const QString& text) { return automation.sendToAgent(paneId, text); },
        [](const QString& text) { QGuiApplication::clipboard()->setText(text); },
        [isRemote] { return isRemote; },
        [] { return Sandbox::bwrapPath(); },
        [&automation](const QString& paneId) { return automation.workerAtWork(paneId); },
        false,
        {},
        [](const QString& root) {
            const auto tree = turns::SnapshotService().writeWorkingTree(root);
            return tree.ok() ? *tree : QString();
        },
    };
    verifyEnv.elsewhere = [&automation](const QString& root) { return automation.checksElsewhereIn(root); };
    verifyModel.setEnvironment(verifyEnv);
    QObject::connect(&config, &Config::changed, &verifyModel, &VerifyModel::reloadAll);
    if (!isRemote) {
        QObject::connect(&turnCoordinator, &TurnCoordinator::turnFinishedWithChanges, &verifyModel,
                         [&verifyModel, &automation](const QString& paneId, const QString& root, const QStringList&) {
                             // cortlandd checks a headless worker, shown in the agent
                             // view or not, and a queue worker.
                             if (!automation.checksElsewhere(paneId)) return verifyModel.turnFinished(paneId, root);
                             verifyModel.turnFinishedElsewhere(root);
                             // Still waiting for an answer: asked again after this turn.
                             automation.askAboutChecks(paneId);
                         });
        QObject::connect(&turnCoordinator, &TurnCoordinator::turnChecked, &verifyModel, &VerifyModel::releaseHeld);
        // Kept as a tab: what cortlandd knew and hadn't run yet is ours.
        QObject::connect(&automation, &Automation::checksReleased, &verifyModel, &VerifyModel::restorePane);
        // A queue worker's in a tab here wait for an answer: asked as for
        // any pane's, and cortlandd runs them once it's saved.
        QObject::connect(&automation, &Automation::checksNeedAnswer, &verifyModel,
                         [&verifyModel](const QString& root) { verifyModel.review(root, true); });
        // cortlandd may have checks waiting for this answer.
        QObject::connect(&verifyModel, &VerifyModel::trustAnswered, &daemonControl, [&daemonControl] {
            daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("verify_answered")}});
        });
        // A queue item's checks on its base run for the cortlandd that asked:
        // with it gone (restarted, replaced), nobody waits for them, and the
        // next removes their worktree.
        QObject::connect(&daemonControl, &DaemonControlClient::disconnected, &verifyModel,
                         [&verifyModel] { verifyModel.stopBaselines(QStringLiteral("cortlandd went away")); });
        QObject::connect(&daemonControl, &DaemonControlClient::reattached, &verifyModel,
                         [&verifyModel] { verifyModel.stopBaselines(QStringLiteral("cortlandd went away")); });
    }
    automation.setVerifyHandler([&verifyModel](const QString& paneId, bool wait,
                                               std::function<void(const QVariantMap&)> done) {
        verifyModel.runForPane(paneId, wait, std::move(done));
    });
    // A queue item's checks on its pinned base (verify_baseline, from cortlandd).
    automation.setBaselineRunner([&verifyModel](const QString& paneId, const QString& dir, int through,
                                                std::function<void(const QVariantMap&)> done, const QString& narrow) {
        verifyModel.runBaseline(paneId, dir, through, std::move(done), narrow);
    }, [&verifyModel](const QString& dir, const QString& why) { return verifyModel.stopBaseline(dir, why); });
    automation.setNarrowRunner([&verifyModel](const QString& paneId, const QString& base,
                                              std::function<void(const QVariantMap&)> done) {
        verifyModel.runNarrow(paneId, base, std::move(done));
    });
    // A proof's "command" parts run as the checks do (proof.h).
    automation.setProofRunner([&verifyModel](const QString& paneId, const QString& root, const QStringList& commands,
                                             int timeoutSeconds, std::function<void(const QList<proof::Ran>&)> done,
                                             std::function<void(bool)> waiting, const QStringList& files) {
        verifyModel.runProofCommands(paneId, root, commands, timeoutSeconds, std::move(done), std::move(waiting), {}, files);
    });
    // Its "screenshot" parts, and Try it's site (proofsite.h).
    automation.setShotRunner([&verifyModel](const QString& paneId, const QString& root,
                                            const QList<QList<proof::Step>>& parts, const proof::Config& config,
                                            std::function<void(const QList<proof::Ran>&)> done, const QString& log) {
        verifyModel.runProofShots(paneId, root, parts, config, std::move(done), {}, log);
    });
    automation.setSiteRunner([&verifyModel](const QString& paneId, const QString& root, const proof::Config& config,
                                            bool stop, std::function<void(bool, const QString&, const QString&)> done) {
        if (stop) {
            verifyModel.stopProofSite(paneId);
            done(true, {}, {});
            return;
        }
        verifyModel.startProofSite(paneId, root, config, std::move(done));
    });
    automation.setSiteRefusal([&verifyModel](const QString& root) { return verifyModel.siteRefusal(root); });
    automation.setProofAgain(&verifyModel);
    qmlRegisterUncreatableType<Theme>("Cortland", 1, 0, "Theme", "Theme is provided by the app");

    QVariantMap launch;
    launch["command"] = command;
    launch["directory"] = parser.value(dirOpt);
    launch["scripted"] = parser.isSet(scriptOpt);
    launch["firstRun"] = firstRun;
    // A scripted run saves and restores sessions only when given its own file.
    launch["sessionTest"] = qEnvironmentVariableIsSet("CORTLAND_SESSION_FILE");
    launch["daemonCheck"] = daemonCheck;
    if (daemonOwnsControl && daemonControl.displacedPrevious()) {
        const QString prevLabel = daemonControl.previousWindow().value(QStringLiteral("label")).toString();
        launch["takeoverNotice"] =
            QCoreApplication::translate("Main", "Took over sessions from %1.")
                .arg(prevLabel.isEmpty() ? QCoreApplication::translate("Main", "another window") : prevLabel);
    }

    // Declared before the engine so it outlives every binding that reads it.
    std::unique_ptr<RemoteWorkspaceBackend> remoteWorkspace;
    auto bindRemoteWorkspace = [&] {
        if (!isRemote || !remoteTransport) return;
        const bool fsSup = daemonControl.hasCapability(QStringLiteral("fs"));
        if (!remoteWorkspace) {
            remoteWorkspace = std::make_unique<RemoteWorkspaceBackend>(remoteTransport.get(), fsSup);
            WorkspaceBackend::setCurrent(remoteWorkspace.get());
        }
        remoteWorkspace->applyCapabilities(daemonControl.capabilities(), daemonControl.tools());
    };
    if (isRemote && remoteTransport && daemonOwnsControl) {
        bindRemoteWorkspace();
    }

    WorktreeModel worktreeModel;
    GitPanelModel gitModel;
    // Which worktree the Changes panel shows, and these models follow.
    ChangesSelection changesSelection(&gitModel, &worktreeModel);
    // A repository nested in a workspace a sandboxed pane can write is never
    // shown there, nor is git run in it: its config is the sandbox's.
    const auto sandboxRoots = [&automation] {
        worktree::SandboxRoots out;
        for (TerminalView* v : automation.panes()) {
            if (!v || v->sandboxRoot().isEmpty()) continue;
            out.all << v->sandboxRoot();
            if (!v->sandboxGitConfigProtected()) out.unprotected << v->sandboxRoot();
        }
        return out;
    };
    gitModel.setSandboxRoots(sandboxRoots);
    worktreeModel.setSandboxRoots(sandboxRoots);
    // The Changes panel's PR section follows the panel's repository and
    // branch, and refreshes after the panel's own push or commit.
    PullRequestModel prModel;
    prModel.setEnvironment({
        [&automation] {
            QList<reviewcomments::AgentPane> out;
            for (const QVariant& v : automation.reviewAgentPanes()) {
                const QVariantMap m = v.toMap();
                out << reviewcomments::AgentPane{m.value("id").toString(), m.value("label").toString(),
                                                 m.value("directory").toString(), m.value("runsAgent").toBool(),
                                                 m.value("worktree").toString()};
            }
            return out;
        },
        [&automation](const QString& paneId, const QString& text) { return automation.sendToAgent(paneId, text); },
        [](const QString& text) { QGuiApplication::clipboard()->setText(text); },
        [](const QString& url) { QDesktopServices::openUrl(QUrl(url)); },
    });
    QObject::connect(&gitModel, &GitPanelModel::changed, &prModel,
                     [&] { prModel.setRepository(gitModel.repositoryRoot(), gitModel.branch()); });
    QObject::connect(&gitModel, &GitPanelModel::operationFinished, &prModel,
                     [&](const QString&, bool success, const QString&, const QString& root) {
                         if (success) prModel.invalidate(root);
                     });
    FileTreeModel fileTree;
    SearchModel searchModel;
    Desktop desktop;
    Palette paletteHelper;
    QuickOpenModel quickOpenModel;
    RemoteHelper remoteHelper(remoteTransport.get(), &config);
    QObject::connect(&daemonControl, &DaemonControlClient::displaced, &automation,
                     [&](const QString&, bool, qint64) {
                         for (TerminalView* v : automation.panes()) {
                             if (v) v->pauseForDisplacement();
                         }
                         if (remoteWorkspace) remoteWorkspace->setPaused(true);
                         // A paused window is attached nowhere: no indicator.
                         multiWindow.clear();
                     });
    auto afterPromptAttach = [&](bool wasDisplaced) {
        DaemonPty::setDefaultWindowToken(daemonControl.windowToken());
        attachDaemonControlUi();
        resetMultiWindow();
        if (isRemote) {
            bindRemoteWorkspace();
            remoteHelper.setFsSupported(remoteWorkspace && remoteWorkspace->isSupported());
            if (remoteWorkspace) remoteWorkspace->setPaused(false);
        }
        if (wasDisplaced) {
            for (TerminalView* v : automation.panes()) {
                if (v) v->resumeFromDisplacement();
            }
        }
    };
    QObject::connect(&daemonControl, &DaemonControlClient::takeoverFinished, &automation,
                     [afterPromptAttach](bool ok, const QString&, bool wasDisplaced) {
                         if (ok) afterPromptAttach(wasDisplaced);
                     });
    QObject::connect(&daemonControl, &DaemonControlClient::alongsideFinished, &automation,
                     [afterPromptAttach](bool ok, const QString&) {
                         if (ok) afterPromptAttach(false);
                     });

    if (isRemote) {
        remoteHelper.setRemoteMode(remoteSpec, remoteIsManaged);
        remoteHelper.setFsSupported(remoteWorkspace && remoteWorkspace->isSupported());
        QObject::connect(&daemonControl, &DaemonControlClient::reattached, &remoteHelper, [&](const QJsonObject&) {
            bindRemoteWorkspace();
            remoteHelper.setFsSupported(remoteWorkspace && remoteWorkspace->isSupported());
        });
        if (!remotePathNotice.isEmpty()) remoteHelper.setExtraNotice(remotePathNotice);
        if (remotePendingConsent) {
            remoteHelper.setPendingConsent(
                remoteConsentInfo, [&](const RemoteHostSpec& connectSpec, QString* errOut) -> bool {
                    auto rt = std::make_unique<RemoteTransport>(connectSpec);
                    QString startErr;
                    if (!rt->start(10000, &startErr)) {
                        if (errOut) *errOut = startErr;
                        return false;
                    }
                    remoteTransport = std::move(rt);
                    DaemonPty::setRemoteTransport(remoteTransport.get());
                    remoteHelper.setTransport(remoteTransport.get());
                    if (daemonControl.attach(QString(), QString(), desk.sessionAutoApprove(), 5000, cliTakeover)) {
                        DaemonPty::setDefaultWindowToken(daemonControl.windowToken());
                        attachDaemonControlUi();
                        bindRemoteWorkspace();
                        remoteHelper.setFsSupported(remoteWorkspace && remoteWorkspace->isSupported());
                    } else if (daemonControl.alreadyAttached()) {
                        daemonControl.setPendingTakeover(true);
                    }
                    return true;
                });
        }
    }
    // Preferences → Integrations. An installed Omarchy bar widget follows
    // this build, as the agent hooks do (never installed from here).
    Integrations integrations;
    Diagnostics diagnostics;
    if (!parser.isSet(scriptOpt)) integrations.refreshBarWidget();
    // `[editor] show_hidden_files`, as on the Mac; the palette toggles it.
    auto applyEditor = [&] { fileTree.setShowHidden(config.value("editor", "show_hidden_files", false).toBool()); };
    QObject::connect(&config, &Config::changed, &fileTree, applyEditor);
    applyEditor();
    // Search follows the tree's root: the repository, or the folder outside one.
    QObject::connect(&fileTree, &FileTreeModel::rootChanged, &searchModel,
                     [&] { searchModel.setDirectory(fileTree.root()); });
    // The proof card (proofcard.h): a "Proof ready" row, or a proof line,
    // opens it in the main area. Declared before the engine so it outlives
    // every binding that reads it.
    ProofCard proofCard;
    proofCard.setEnvironment({
        [&automation](const QString& paneId) { return automation.inboxRow(paneId); },
        [&verifyModel](const QString& paneId, const QVariantMap& row) {
            proofcard::Checks c;
            c.state = row.value("checks").toString();
            if (c.state.isEmpty()) c.state = verifyModel.paneChecks().value(paneId).toString();
            const QString root = row.value("proofRoot").toString();
            if (!root.isEmpty()) {
                const QVariantMap vs = verifyModel.stateFor(root);
                if (vs.value("pane").toString() == paneId && vs.value("status").toString() == "done") {
                    c.passed = vs.value("passed").toInt();
                    c.failed = vs.value("failed").toInt();
                    c.total = int(vs.value("checks").toList().size());
                }
            }
            return c;
        },
        [](const QString& directory, bool* linked, QString* branch) {
            const git::HeadInfo h = git::headAt(directory);
            *linked = h.linkedWorktree && h.root == QDir::cleanPath(directory);
            *branch = h.branch;
        },
        [&automation](const QString& paneId, const QString& text) { return automation.sendToAgent(paneId, text); },
        [&proofCard](const QJsonObject& request, ProofCard::Reply reply) {
            // Try it waits for the site to answer ([proof] serve_timeout, at most 600 s).
            const QString action = request.value("action").toString();
            const bool site = action == "task_proof_try" && !request.value("stop").toBool();
            // Run again answers once everything has run, each part under its own limit.
            const bool again = action == "task_proof_again";
            controlRequest(Automation::socketPath(), request, &proofCard, reply, again ? 0 : site ? 620000 : 15000);
        },
        [](const QJsonObject& request) { controlRequestNow(Automation::socketPath(), request); },
        [](const QUrl& url) { QDesktopServices::openUrl(url); },
        // A remote window's proofs have their files on that host, not here.
        [isRemote](const QString& paneId, const proof::Proof& p) {
            return isRemote ? QVariantList() : prooffiles::list(paneId, p);
        },
    });
    // Finished proof whose pane closed (keptproof.h): cortlandd keeps it for
    // every window; Dismiss goes to it.
    automation.setKeptProofs(
        [&daemonControl] { return daemonControl.isAttached() && daemonControl.hasCapability(QStringLiteral("kept_proofs")); },
        [&automation](const QString& id) {
            controlRequest(Automation::socketPath(), {{"action", "task_proof_dismiss"}, {"id", id}}, &automation,
                           [](bool, const QJsonObject&, const QString&) {});
        });
    // Try it's site doesn't outlive the window.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &proofCard, &ProofCard::stopTryNow);
    QObject::connect(&automation, &Automation::agentRowsChanged, &proofCard, &ProofCard::refresh);
    QObject::connect(&verifyModel, &VerifyModel::changed, &proofCard, &ProofCard::refresh);
    QObject::connect(&worktreeModel, &WorktreeModel::mergeSucceeded, &proofCard,
                     [&proofCard](const QString&, const QString& path) { proofCard.worktreeMerged(path); });

    QQmlApplicationEngine engine;
    engine.addImageProvider(QString::fromLatin1(QueuePictures::kName), new QueuePictures);
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("proofCard", &proofCard);
    engine.rootContext()->setContextProperty("appTheme", &theme);
    engine.rootContext()->setContextProperty("config", &config);
    engine.rootContext()->setContextProperty("paneLayout", &paneLayout);
    engine.rootContext()->setContextProperty("session", &session);
    engine.rootContext()->setContextProperty("windowState", &windowState);
    engine.rootContext()->setContextProperty("automation", &automation);
    engine.rootContext()->setContextProperty("notifier", &notifier);
    engine.rootContext()->setContextProperty("agentInstaller", &agentInstaller);
    engine.rootContext()->setContextProperty("approvals", &desk);
    engine.rootContext()->setContextProperty("handoffs", &handoffs);
    engine.rootContext()->setContextProperty("recall", &recall);
    engine.rootContext()->setContextProperty("worktreeModel", &worktreeModel);
    engine.rootContext()->setContextProperty("gitModel", &gitModel);
    engine.rootContext()->setContextProperty("changesSelection", &changesSelection);
    engine.rootContext()->setContextProperty("prModel", &prModel);
    engine.rootContext()->setContextProperty("verifyModel", &verifyModel);
    engine.rootContext()->setContextProperty("riskCenter", &riskCenter);
    engine.rootContext()->setContextProperty("fileTree", &fileTree);
    engine.rootContext()->setContextProperty("searchModel", &searchModel);
    engine.rootContext()->setContextProperty("desktop", &desktop);
    engine.rootContext()->setContextProperty("paletteHelper", &paletteHelper);
    engine.rootContext()->setContextProperty("quickOpenModel", &quickOpenModel);
    engine.rootContext()->setContextProperty("remoteHelper", &remoteHelper);
    engine.rootContext()->setContextProperty("daemonControl", &daemonControl);
    engine.rootContext()->setContextProperty("multiWindow", &multiWindow);
    engine.rootContext()->setContextProperty("queueEvents", QueueEvents::instance());
    engine.rootContext()->setContextProperty("integrations", &integrations);
    engine.rootContext()->setContextProperty("diagnostics", &diagnostics);
    engine.rootContext()->setContextProperty("turnTracker", &turnCoordinator);
    engine.rootContext()->setContextProperty("launch", launch);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    // Focusing this window counts as focusing its current pane (Step 4c,
    // decision 3): with several windows attached it takes the pane's size
    // back; a lone window's focus changes nothing.
    if (auto* rootWindow = qobject_cast<QQuickWindow*>(engine.rootObjects().first())) {
        QObject::connect(rootWindow, &QWindow::activeChanged, &daemonControl, [&daemonControl, &automation, rootWindow] {
            if (!rootWindow->isActive() || !daemonControl.isAttached()) return;
            const QString paneId = automation.property("currentPaneId").toString();
            if (paneId.isEmpty()) return;
            daemonControl.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("focus")},
                                            {QStringLiteral("paneId"), paneId},
                                            {QStringLiteral("activated"), true}});
        });
    }

    if (::pipe2(g_sigPipe, O_NONBLOCK | O_CLOEXEC) == 0) {
        auto* sigNotifier = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(sigNotifier, &QSocketNotifier::activated, &app, [&] {
            char buf[16];
            while (::read(g_sigPipe[0], buf, sizeof buf) > 0) {}
            app.quit();
        });
        ::signal(SIGTERM, handleQuitSignal);
        ::signal(SIGINT, handleQuitSignal);
    }

    if (parser.isSet(scriptOpt)) {
        QFile f(parser.value(scriptOpt));
        if (!f.open(QIODevice::ReadOnly)) qFatal("cannot read script %s", qPrintable(f.fileName()));
        auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
        new ScriptRunner(window, QString::fromUtf8(f.readAll()).split('\n'));
    }
    const int rc = app.exec();
    WorkspaceBackend::setCurrent(nullptr);
    if (remoteWorkspace) remoteWorkspace->stop();
    remoteWorkspace.reset();
    daemonControl.detach();
    DaemonPty::setDefaultWindowToken({});
    DaemonPty::setRemoteTransport(nullptr);
    if (remoteTransport) remoteTransport->stop();
    if (g_sigPipe[0] >= 0) ::close(g_sigPipe[0]);
    if (g_sigPipe[1] >= 0) ::close(g_sigPipe[1]);
    return rc;
}
