// cortlandd: per-user persistent PTY daemon for Cortland.

#include "daemonserver.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QSocketNotifier>

#include <csignal>
#include <cstdio>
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
    ::signal(SIGPIPE, SIG_IGN);

    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("cortlandd"));
    app.setApplicationVersion(QStringLiteral("0.1.0"));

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
    parser.addOptions({socketOpt, idleOpt, replayOpt, exitedTtlOpt, takeoverOpt});
    parser.process(app);

    QString socketPath = parser.value(socketOpt);
    if (socketPath.isEmpty()) socketPath = cortlandd::defaultSocketPath();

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

    cortlandd::DaemonServer server(socketPath, idleMs, replayBytes, exitedTtlMs);
    const bool started = parser.isSet(takeoverOpt) ? server.takeoverAndListen() : server.listen();
    if (!started) {
        cortlandd::logMessage(QStringLiteral("cortlandd"), server.lastError());
        std::fprintf(stderr, "cortlandd: %s\n", qPrintable(server.lastError()));
        return 1;
    }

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
