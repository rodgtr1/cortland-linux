// cortlandd: per-user persistent PTY daemon for Cortland.

#include "daemonbridge.h"
#include "daemonserver.h"
#include "ptyprocess.h"
#include "gitguard.h"
#include "shellintegration.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QSocketNotifier>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {

int g_sigPipe[2] = {-1, -1};

void handleSignal(int) {
    const char b = 1;
    [[maybe_unused]] const ssize_t ignored = ::write(g_sigPipe[1], &b, 1);
}

} // namespace

int main(int argc, char* argv[]) {
    // A sandboxed pane's bwrap parent (Pty::setSandboxParent): nothing else
    // of the daemon, not even Qt, runs in it.
    if (argc > 2 && std::strcmp(argv[1], Pty::kSandboxParentFlag) == 0) Pty::runSandboxParent(argv + 2);
    // This very binary, even once an update has replaced its file.
    Pty::setSandboxParent(QStringLiteral("/proc/self/exe"));

    ::signal(SIGPIPE, SIG_IGN);
    ::signal(SIGHUP, SIG_IGN);

    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("cortlandd"));
    app.setApplicationVersion(QStringLiteral("1.1.1"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Cortland persistent PTY daemon."));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption socketOpt(QStringLiteral("socket"), QStringLiteral("Unix socket path."), QStringLiteral("path"));
    QCommandLineOption idleOpt(QStringLiteral("idle-timeout"),
                               QStringLiteral("Exit after MS milliseconds with no sessions or clients."),
                               QStringLiteral("ms"));
    QCommandLineOption replayOpt(QStringLiteral("replay-bytes"),
                                 QStringLiteral("Per-session output ring buffer capacity in bytes."),
                                 QStringLiteral("bytes"));
    QCommandLineOption exitedTtlOpt(QStringLiteral("exited-ttl"),
                                    QStringLiteral("Retain exited detached sessions for MS milliseconds."),
                                    QStringLiteral("ms"));
    QCommandLineOption takeoverOpt(QStringLiteral("takeover"),
                                   QStringLiteral("Take over live sessions from an existing v2+ cortlandd at --socket."));
    QCommandLineOption controlSocketOpt(QStringLiteral("control-socket"),
                                        QStringLiteral("Control socket path (cortland.sock)."),
                                        QStringLiteral("path"));
    QCommandLineOption noControlSocketOpt(QStringLiteral("no-control-socket"),
                                          QStringLiteral("Disable the control socket."));
    QCommandLineOption configOpt(QStringLiteral("config"),
                                 QStringLiteral("Config file path (config.toml)."),
                                 QStringLiteral("path"));
    QCommandLineOption bridgeOpt(QStringLiteral("bridge"),
                                 QStringLiteral("Run as a stdio multiplexer bridging stdin/stdout to cortlandd.sock."));
    QCommandLineOption noLingerCheckOpt(QStringLiteral("no-linger-check"),
                                        QStringLiteral("Skip systemd loginctl linger check in --bridge mode."));
    QCommandLineOption buildIdOpt(QStringLiteral("build-id"),
                                  QStringLiteral("Print the daemon build ID and exit."));
    QCommandLineOption sessionCountOpt(QStringLiteral("session-count"),
                                       QStringLiteral("Print the number of active sessions on --socket and exit."));
    QCommandLineOption stopOpt(QStringLiteral("stop"),
                               QStringLiteral("Stop the running cortlandd on --socket cleanly and exit."));
    QCommandLineOption takeoverDetachedOpt(
        QStringLiteral("takeover-detached"),
        QStringLiteral("Launch --takeover detached and wait until this build answers on --socket."));
    QCommandLineOption remoteManagedOpt(
        QStringLiteral("remote-managed"),
        QStringLiteral("Keep shell integration and sockets inside ~/.local/share/cortland/remote/ and runtime dir."));
    parser.addOptions({socketOpt, idleOpt, replayOpt, exitedTtlOpt, takeoverOpt, controlSocketOpt, noControlSocketOpt,
                       configOpt, bridgeOpt, noLingerCheckOpt, buildIdOpt, sessionCountOpt, stopOpt,
                       takeoverDetachedOpt, remoteManagedOpt});
    parser.process(app);

    if (parser.isSet(buildIdOpt)) {
        std::printf("%s\n", qPrintable(cortlandd::buildId()));
        return 0;
    }

    const QString defaultDaemonSock = cortlandd::defaultSocketPath();
    QString socketPath = parser.value(socketOpt);
    const bool customDaemonSock = !socketPath.isEmpty() && socketPath != defaultDaemonSock;
    if (socketPath.isEmpty()) socketPath = defaultDaemonSock;

    const bool remoteManaged = parser.isSet(remoteManagedOpt) ||
                               cortlandd::isManagedRemoteBinary(QCoreApplication::applicationFilePath());

    QString controlSocketPath;
    if (!parser.isSet(noControlSocketOpt)) {
        if (parser.isSet(controlSocketOpt)) {
            controlSocketPath = parser.value(controlSocketOpt);
        } else if (!customDaemonSock) {
            if (remoteManaged) {
                // Keep the managed remote install strictly outside ~/.config/cortland.
                controlSocketPath = QFileInfo(socketPath).path() + QStringLiteral("/cortland.sock");
            } else {
                // Only default to the user's control socket when running on the
                // default daemon socket; tests or dev runs with a custom --socket
                // must pass --control-socket explicitly so they never touch the
                // live ~/.config/cortland/cortland.sock.
                controlSocketPath = cortlandd::defaultControlSocketPath();
            }
        }
    }
    const QString configPath = parser.isSet(configOpt) ? parser.value(configOpt) : qEnvironmentVariable("CORTLAND_CONFIG_FILE");

    if (parser.isSet(sessionCountOpt)) {
        return cortlandd::runSessionCount(socketPath);
    }
    if (parser.isSet(stopOpt)) {
        return cortlandd::runStopDaemon(socketPath);
    }
    if (parser.isSet(takeoverDetachedOpt)) {
        return cortlandd::runTakeoverDetached(socketPath, controlSocketPath, configPath, customDaemonSock,
                                              remoteManaged);
    }
    if (parser.isSet(bridgeOpt)) {
        return cortlandd::runBridge(socketPath, controlSocketPath, configPath, customDaemonSock,
                                    parser.isSet(noLingerCheckOpt), remoteManaged);
    }

    // Install shell integration scripts and shims so serverPrepare panes emit
    // OSC 7 (cwd) and OSC 133 (prompt marks). Managed remote installs keep
    // everything under ~/.local/share/cortland/remote/shell/ so ~/.config/cortland
    // is never touched on the remote host.
    if (remoteManaged) {
        shellintegration::setBaseDirectory(QDir::homePath() + QStringLiteral("/.local/share/cortland/remote/shell"));
        const QString currentDir = QDir::homePath() + QStringLiteral("/.local/share/cortland/remote/current");
        const QString helperDir = QFileInfo::exists(currentDir + QStringLiteral("/cortland-agent-status"))
                                      ? currentDir
                                      : QCoreApplication::applicationDirPath();
        shellintegration::setRemoteManagedMode(true, helperDir);
        gitguard::setRecordFile(shellintegration::baseDirectory() + QStringLiteral("/sandboxed-checkouts.json"));
    }
    shellintegration::install();

    int idleMs = cortlandd::kDefaultIdleTimeoutMs;
    if (parser.isSet(idleOpt)) {
        bool ok = false;
        const int v = parser.value(idleOpt).toInt(&ok);
        if (ok && v >= 0) idleMs = v;
    } else if (qEnvironmentVariableIsSet("CORTLAND_DAEMON_IDLE_MS")) {
        bool ok = false;
        const int v = qEnvironmentVariable("CORTLAND_DAEMON_IDLE_MS").toInt(&ok);
        if (ok && v >= 0) idleMs = v;
    }

    qsizetype replayBytes = cortlandd::kDefaultReplayCapacity;
    if (parser.isSet(replayOpt)) {
        bool ok = false;
        const qint64 v = parser.value(replayOpt).toLongLong(&ok);
        if (ok && v >= 0) replayBytes = qsizetype(v);
    } else if (qEnvironmentVariableIsSet("CORTLAND_DAEMON_REPLAY_BYTES")) {
        bool ok = false;
        const qint64 v = qEnvironmentVariable("CORTLAND_DAEMON_REPLAY_BYTES").toLongLong(&ok);
        if (ok && v >= 0) replayBytes = qsizetype(v);
    }

    int exitedTtlMs = cortlandd::kDefaultExitedRetentionMs;
    if (parser.isSet(exitedTtlOpt)) {
        bool ok = false;
        const int v = parser.value(exitedTtlOpt).toInt(&ok);
        if (ok && v >= 0) exitedTtlMs = v;
    } else if (qEnvironmentVariableIsSet("CORTLAND_DAEMON_EXITED_TTL_MS")) {
        bool ok = false;
        const int v = qEnvironmentVariable("CORTLAND_DAEMON_EXITED_TTL_MS").toInt(&ok);
        if (ok && v >= 0) exitedTtlMs = v;
    }

    cortlandd::DaemonServer server(socketPath, idleMs, replayBytes, exitedTtlMs,
                                   cortlandd::kMaxRetainedExitedSessions, nullptr, controlSocketPath, configPath,
                                   remoteManaged);
    const bool started = parser.isSet(takeoverOpt) ? server.takeoverAndListen() : server.listen();
    if (!started) {
        cortlandd::logMessage(QStringLiteral("cortlandd"), server.lastError());
        std::fprintf(stderr, "cortlandd: %s\n", qPrintable(server.lastError()));
        return 1;
    }
    if (server.takeoverNoOp()) return 0;

    QObject::connect(&server, &cortlandd::DaemonServer::idleTimeout, &app, &QCoreApplication::quit);
    QObject::connect(&server, &cortlandd::DaemonServer::handoffComplete, &app, &QCoreApplication::quit);

    if (::pipe2(g_sigPipe, O_NONBLOCK | O_CLOEXEC) == 0) {
        auto* sigNotifier = new QSocketNotifier(g_sigPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(sigNotifier, &QSocketNotifier::activated, &app, [&] {
            char buf[16];
            while (::read(g_sigPipe[0], buf, sizeof buf) > 0) {}
            app.quit();
        });
        ::signal(SIGTERM, handleSignal);
        ::signal(SIGINT, handleSignal);
    }

    const int rc = app.exec();
    server.close();
    if (g_sigPipe[0] >= 0) ::close(g_sigPipe[0]);
    if (g_sigPipe[1] >= 0) ::close(g_sigPipe[1]);
    return rc;
}
