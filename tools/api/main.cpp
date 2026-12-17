#include "apiserver.h"

#include <QCoreApplication>
#include <QDir>
#include <QSocketNotifier>
#include <csignal>
#include <cstdio>
#include <sys/socket.h>
#include <unistd.h>

namespace {

int g_sigFd[2] = {-1, -1};

void handleSignal(int) {
    const char b = 1;
    if (g_sigFd[0] >= 0) {
        const ssize_t ignored = ::write(g_sigFd[0], &b, 1);
        (void)ignored;
    }
}

void installSignalHandlers(QCoreApplication& app) {
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, g_sigFd) != 0) return;
    auto* notifier = new QSocketNotifier(g_sigFd[1], QSocketNotifier::Read, &app);
    QObject::connect(notifier, &QSocketNotifier::activated, &app, [&app] {
        char buf[16];
        while (::read(g_sigFd[1], buf, sizeof buf) > 0) {}
        app.quit();
    });
    struct sigaction sa{};
    sa.sa_handler = handleSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

}  // namespace

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("cortland-api"));

    // Pairing: print this device's API token (creating it the first time),
    // or replace it, which unpairs every client that has the old one.
    const QStringList args = app.arguments().mid(1);
    if (!args.isEmpty()) {
        const QString path = api::defaultApiTokenPath();
        if (args == QStringList{QStringLiteral("--print-token")} ||
            args == QStringList{QStringLiteral("--rotate-token")}) {
            const QByteArray token = args.first() == QLatin1String("--rotate-token")
                                         ? api::rotateApiToken(path)
                                         : api::ensureApiToken(path);
            if (token.isEmpty()) {
                std::fprintf(stderr, "cortland-api: can't read or create %s\n", qPrintable(path));
                return 1;
            }
            std::printf("%s\n", token.constData());
            return 0;
        }
        std::fprintf(stderr,
                     "usage: cortland-api [--print-token | --rotate-token]\n"
                     "  --print-token   print the token clients send as\n"
                     "                  \"Authorization: Bearer <token>\" (made the first time)\n"
                     "  --rotate-token  replace it; clients with the old one are refused\n");
        return args == QStringList{QStringLiteral("--help")} ? 0 : 2;
    }

    installSignalHandlers(app);

    // XDG_RUNTIME_DIR is required: never fall back to ~/.config/cortland/,
    // which is mounted into sandboxed panes.
    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    if (runtimeDir.isEmpty()) {
        std::fprintf(stderr, "cortland-api: XDG_RUNTIME_DIR is not set\n");
        return 1;
    }

    api::ServerOptions opts;
    opts.listenSocketPath = QDir::cleanPath(runtimeDir) + QStringLiteral("/cortland/api.sock");
    // Production always restricts peer connections to root (tailscaled).
    // No environment variable, flag, or config key can override this.
    opts.allowedPeerUid = 0;

    api::ApiServer server(opts);
    if (!server.start()) {
        std::fprintf(stderr, "cortland-api: failed to read or create the API token %s, or to listen on %s\n",
                     qPrintable(server.tokenPath()), qPrintable(opts.listenSocketPath));
        return 1;
    }

    const int code = app.exec();
    server.stop();
    if (g_sigFd[0] >= 0) ::close(g_sigFd[0]);
    if (g_sigFd[1] >= 0) ::close(g_sigFd[1]);
    return code;
}
