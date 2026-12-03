#include "singleinstance.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace singleinstance {

Result forwardNewTab(const QString& socketPath, const QString& cwd, const QString& command, int timeoutMs) {
    const QByteArray path = QFile::encodeName(socketPath);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.isEmpty() || size_t(path.size()) >= sizeof(addr.sun_path)) return Result::NotRunning;
    memcpy(addr.sun_path, path.constData(), size_t(path.size()));
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return Result::NotRunning;
    // A socket file nobody listens on (a crashed instance) refuses at once.
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return Result::NotRunning;
    }
    QJsonObject request{{"action", "new_tab"}, {"raise", true}, {"local_only", true}};
    if (!cwd.isEmpty()) request["cwd"] = QFileInfo(cwd).absoluteFilePath();
    if (!command.isEmpty()) request["exec"] = command;
    const QByteArray line = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
    qsizetype off = 0;
    while (off < line.size()) {
        const ssize_t n = ::send(fd, line.constData() + off, size_t(line.size() - off), MSG_NOSIGNAL);
        if (n > 0) off += n;
        else if (n < 0 && errno == EINTR) continue;
        else {
            ::close(fd);
            return Result::NotRunning;
        }
    }
    // The reply, within the time limit: a hung instance doesn't hang the launch.
    QByteArray reply;
    QElapsedTimer clock;
    clock.start();
    while (!reply.contains('\n')) {
        const qint64 left = timeoutMs - clock.elapsed();
        if (left <= 0) break;
        pollfd p{fd, POLLIN, 0};
        const int ready = ::poll(&p, 1, int(left));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;
        char buf[4096];
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n > 0) reply.append(buf, n);
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    ::close(fd);
    const qsizetype nl = reply.indexOf('\n');
    if (nl < 0) return Result::NotRunning;
    const QJsonObject answer = QJsonDocument::fromJson(reply.left(nl)).object();
    if (answer.value("ok").toBool()) return Result::Forwarded;
    // cortlandd owns the control socket when no window is open and replies
    // no_window: true; launch the GUI normally so it attaches to cortlandd.
    if (answer.value("no_window").toBool() || answer.value("error").toString() == QLatin1String("No window attached"))
        return Result::NotRunning;
    // It's running but refused (the tab limit, say): say why, and don't start
    // a second instance that would take its socket.
    fprintf(stderr, "cortland: %s\n", qPrintable(answer.value("error").toString(QStringLiteral("the running Cortland refused a new tab"))));
    return Result::Refused;
}

InstanceLock::~InstanceLock() { release(); }

InstanceLock::InstanceLock(InstanceLock&& other) noexcept : m_fd(other.m_fd) { other.m_fd = -1; }

InstanceLock& InstanceLock::operator=(InstanceLock&& other) noexcept {
    if (this != &other) {
        release();
        m_fd = other.m_fd;
        other.m_fd = -1;
    }
    return *this;
}

QString InstanceLock::lockPathFor(const QString& controlSocketPath) {
    return controlSocketPath + QStringLiteral(".lock");
}

bool InstanceLock::tryAcquire(const QString& controlSocketPath) {
    release();
    if (controlSocketPath.isEmpty()) return false;
    const QString lockPath = lockPathFor(controlSocketPath);
    QDir().mkpath(QFileInfo(lockPath).absolutePath());
    const QByteArray encoded = QFile::encodeName(lockPath);
    const int fd = ::open(encoded.constData(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return false;
    }
    m_fd = fd;
    return true;
}

void InstanceLock::release() {
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
}

Result acquireOrForward(const QString& socketPath, const QString& cwd, const QString& command, InstanceLock& lockOut,
                        int retryTimeoutMs) {
    // Fast path: if a window is already serving, forward immediately.
    const Result first = forwardNewTab(socketPath, cwd, command, std::min(1000, std::max(100, retryTimeoutMs)));
    if (first != Result::NotRunning) return first;

    if (lockOut.tryAcquire(socketPath)) return Result::NotRunning;

    // Another GUI process holds the lock (still starting up or temporarily busy).
    // Retry forwarding until it becomes ready or the budget expires; never open
    // a second window while the lock is held.
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < retryTimeoutMs) {
        ::usleep(100000);
        const int left = int(retryTimeoutMs - clock.elapsed());
        if (left <= 0) break;
        const Result r = forwardNewTab(socketPath, cwd, command, std::min(1000, left));
        if (r != Result::NotRunning) return r;
        if (lockOut.tryAcquire(socketPath)) return Result::NotRunning;
    }
    fprintf(stderr, "cortland: another Cortland window is already starting or not responding\n");
    return Result::Refused;
}

} // namespace singleinstance
