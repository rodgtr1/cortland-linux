#include "ipcclient.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace ipc {
namespace {

constexpr qsizetype kMaxReply = 16 * 1024 * 1024;

// An unconnected socket, and Cortland's address in `addr`; -1 on failure.
int newSocket(sockaddr_un* addr) {
    const QByteArray path = QFile::encodeName(socketPath());
    addr->sun_family = AF_UNIX;
    if (path.isEmpty() || size_t(path.size()) >= sizeof(addr->sun_path)) return -1;
    memcpy(addr->sun_path, path.constData(), size_t(path.size()));
    return ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
}

int connectSocket() {
    sockaddr_un addr{};
    const int fd = newSocket(&addr);
    if (fd < 0) return -1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool writeAll(int fd, const QByteArray& data) {
    qsizetype off = 0;
    while (off < data.size()) {
        // MSG_NOSIGNAL: a server that hangs up early must not kill the client.
        const ssize_t n = ::send(fd, data.constData() + off, size_t(data.size() - off), MSG_NOSIGNAL);
        if (n > 0) off += n;
        else if (n < 0 && errno == EINTR) continue;
        else return false;
    }
    return true;
}

// Opens a connection and writes the request line; -1 on failure.
int openRequest(const QJsonObject& request, bool halfClose) {
    const int fd = connectSocket();
    if (fd < 0) return -1;
    if (!writeAll(fd, QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n')) {
        ::close(fd);
        return -1;
    }
    if (halfClose) ::shutdown(fd, SHUT_WR);
    return fd;
}

int msLeft(const QDeadlineTimer& deadline) { return int(deadline.remainingTime()); }

// connectSocket, given up at the deadline; errno is then ETIMEDOUT. Connecting
// blocks while Cortland isn't accepting and its queue of connections is full.
int connectBefore(const QDeadlineTimer& deadline) {
    sockaddr_un addr{};
    const int fd = newSocket(&addr);
    if (fd < 0) return -1;
    while (true) {
        // The send timeout bounds connect() too. A non-blocking connect to a
        // full Unix socket fails at once, with nothing to poll for.
        const int ms = qMax(1, msLeft(deadline));  // 0 would mean no timeout
        const timeval wait{ms / 1000, (ms % 1000) * 1000};
        if (::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof wait) != 0) break;
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) return fd;
        if (errno != EINTR && errno != EAGAIN) break;
        if (deadline.hasExpired()) {
            errno = ETIMEDOUT;
            break;
        }
    }
    const int why = errno;
    ::close(fd);
    errno = why;
    return -1;
}

// writeAll, given up at the deadline; errno is then ETIMEDOUT. It doesn't rely
// on the send timeout, which starts again whenever the server reads a little.
bool writeBefore(int fd, const QByteArray& data, const QDeadlineTimer& deadline) {
    qsizetype off = 0;
    while (off < data.size()) {
        const ssize_t n =
            ::send(fd, data.constData() + off, size_t(data.size() - off), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            off += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0 || errno != EAGAIN) return false;
        if (deadline.hasExpired()) {
            errno = ETIMEDOUT;
            return false;
        }
        pollfd p{fd, POLLOUT, 0};
        ::poll(&p, 1, msLeft(deadline));
    }
    return true;
}

} // namespace

QString socketPath() {
    if (qEnvironmentVariableIsSet("CORTLAND_SOCKET_PATH")) return qEnvironmentVariable("CORTLAND_SOCKET_PATH");
    return QDir::homePath() + "/.config/cortland/cortland.sock";
}

std::optional<QJsonObject> send(const QJsonObject& request) {
    const int fd = openRequest(request, true);
    if (fd < 0) return std::nullopt;
    // Read only to the first newline, not to EOF: a pane shell forked while
    // the request was handled could hold the server's end open.
    QByteArray reply;
    char buf[65536];
    while (!reply.contains('\n') && reply.size() < kMaxReply) {
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n > 0) reply.append(buf, n);
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    ::close(fd);
    const qsizetype nl = reply.indexOf('\n');
    const QJsonDocument doc = QJsonDocument::fromJson(nl >= 0 ? reply.left(nl) : reply);
    if (!doc.isObject()) return std::nullopt;
    return doc.object();
}

bool sendFireAndForget(const QJsonObject& request) {
    const int fd = openRequest(request, true);
    if (fd < 0) return false;
    ::close(fd);
    return true;
}

bool stream(const QJsonObject& request, const std::function<void(const QByteArray&)>& onLine) {
    // The write side stays open: closing it would end the subscription.
    const int fd = openRequest(request, false);
    if (fd < 0) return false;
    QByteArray buffer;
    char buf[65536];
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        buffer.append(buf, n);
        qsizetype nl;
        while ((nl = buffer.indexOf('\n')) >= 0) {
            onLine(buffer.left(nl + 1));
            buffer.remove(0, nl + 1);
        }
    }
    ::close(fd);
    return true;
}

WaitOutcome waitForLine(const QJsonObject& request, int timeoutMs,
                        const std::function<bool(const QByteArray&)>& match) {
    const QDeadlineTimer deadline(qMax(0, timeoutMs));  // a negative one would be forever
    const auto failed = [] { return errno == ETIMEDOUT ? WaitOutcome::TimedOut : WaitOutcome::Disconnected; };
    errno = 0;
    const int fd = connectBefore(deadline);
    if (fd < 0) return failed();
    if (!writeBefore(fd, QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n', deadline)) {
        const WaitOutcome outcome = failed();
        ::close(fd);
        return outcome;
    }
    QByteArray buffer;
    char buf[65536];
    while (true) {
        const int left = msLeft(deadline);
        if (left <= 0) {
            ::close(fd);
            return WaitOutcome::TimedOut;
        }
        pollfd p{fd, POLLIN, 0};
        const int ready = ::poll(&p, 1, left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready == 0) continue;
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ::close(fd);
            return WaitOutcome::Disconnected;
        }
        buffer.append(buf, n);
        qsizetype nl;
        while ((nl = buffer.indexOf('\n')) >= 0) {
            const QByteArray line = buffer.left(nl + 1);
            buffer.remove(0, nl + 1);
            if (match(line)) {
                ::close(fd);
                return WaitOutcome::Matched;
            }
        }
    }
}

QString staleServerError(const QString& error, const QString& runningBuild, const QString& ownBuild) {
    static const QString prefix = QStringLiteral("Unknown command: ");
    if (!error.startsWith(prefix) || ownBuild.isEmpty() || runningBuild == ownBuild) return {};
    const QString action = error.mid(prefix.size()).trimmed();
    const QString running = runningBuild.isEmpty() ? QStringLiteral("an older build") : QStringLiteral("build ") + runningBuild;
    return QStringLiteral("The running Cortland (%1) is older than this cortland-ctl (build %2) and doesn't know %3. "
                          "Restart Cortland (quit it and open it again) to run the version you installed.")
        .arg(running, ownBuild, action);
}

} // namespace ipc
