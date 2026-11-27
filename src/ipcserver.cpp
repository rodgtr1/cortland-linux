#include "ipcserver.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSocketNotifier>
#include <QTimer>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
constexpr qsizetype kMaxRequest = 16 * 1024 * 1024;

void setNonBlocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }
} // namespace

// --- connection ------------------------------------------------------------------

IpcConnection::IpcConnection(int fd, QObject* parent) : QObject(parent), m_fd(fd) {
    setNonBlocking(fd);
    m_notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &IpcConnection::onReadable);
}

IpcConnection::~IpcConnection() { close(); }

void IpcConnection::close() {
    if (m_fd < 0) return;
    if (m_notifier) m_notifier->setEnabled(false);
    ::close(m_fd);
    m_fd = -1;
}

void IpcConnection::onReadable() {
    char buf[4096];
    while (m_fd >= 0) {
        const ssize_t n = ::recv(m_fd, buf, sizeof buf, 0);
        if (n > 0) {
            if (m_gotRequest) continue;  // after the request, input is ignored
            m_buffer.append(buf, n);
            if (m_buffer.size() > kMaxRequest) m_tooLarge = true;
            const qsizetype nl = m_buffer.indexOf('\n');
            if (nl >= 0 && !m_tooLarge) {
                m_gotRequest = true;
                emit requestReady(this, m_buffer.left(nl));
                m_buffer.clear();
            } else if (m_tooLarge && nl >= 0) {
                m_gotRequest = true;
                reply({{"ok", false}, {"error", "Request exceeds maximum size of 16777216 bytes"}});
                return;
            }
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        // EOF: the client finished writing. Before a request that means "the
        // request is what arrived" (a half-close with no newline); after it,
        // only a stream subscriber ends on EOF. A request/response client that
        // half-closed is still waiting for its reply, so stop reading and
        // watch for a real hang-up separately.
        m_notifier->setEnabled(false);
        if (!m_gotRequest) {
            m_gotRequest = true;
            if (m_buffer.trimmed().isEmpty()) {
                close();
                deleteLater();
                return;
            }
            if (m_tooLarge) {
                reply({{"ok", false}, {"error", "Request exceeds maximum size of 16777216 bytes"}});
                return;
            }
            emit requestReady(this, m_buffer);
            m_buffer.clear();
            return;
        }
        if (m_streaming) {
            close();
            emit hungUp(this);
            deleteLater();
        }
        return;
    }
}

bool IpcConnection::writeAll(const QByteArray& data, int timeoutMs) {
    QElapsedTimer clock;
    clock.start();
    qsizetype off = 0;
    while (m_fd >= 0 && off < data.size()) {
        const ssize_t n = ::send(m_fd, data.constData() + off, size_t(data.size() - off), MSG_NOSIGNAL);
        if (n > 0) {
            off += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) {
            const int left = timeoutMs - int(clock.elapsed());
            if (left <= 0) return false;
            pollfd p{m_fd, POLLOUT, 0};
            if (::poll(&p, 1, left) <= 0) return false;
            continue;
        }
        return false;
    }
    return off == data.size();
}

void IpcConnection::reply(const QJsonObject& response) {
    if (m_fd >= 0) writeAll(QJsonDocument(response).toJson(QJsonDocument::Compact) + '\n', 10000);
    close();
    deleteLater();
}

void IpcConnection::watchForHangup() {
    if (m_hangupTimer || m_fd < 0) return;
    m_hangupTimer = new QTimer(this);
    m_hangupTimer->setInterval(1000);
    connect(m_hangupTimer, &QTimer::timeout, this, [this] {
        if (m_fd < 0) {
            m_hangupTimer->stop();
            return;
        }
        pollfd p{m_fd, 0, 0};
        if (::poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR))) {
            m_hangupTimer->stop();
            close();
            emit hungUp(this);
            deleteLater();
        }
    });
    m_hangupTimer->start();
}

bool IpcConnection::beginStream() {
    if (m_fd < 0) return false;
    m_streaming = true;
    // Keep reading (and discarding) so EOF ends the subscription.
    m_notifier->setEnabled(true);
    return true;
}

bool IpcConnection::streamLine(const QJsonObject& event) {
    if (m_fd < 0) return false;
    // A subscriber that can't take a line right now is dropped rather than
    // allowed to hold up every other subscriber.
    pollfd p{m_fd, POLLOUT, 0};
    const QByteArray line = QJsonDocument(event).toJson(QJsonDocument::Compact) + '\n';
    if (::poll(&p, 1, 0) <= 0 || !writeAll(line, 0)) {
        ::shutdown(m_fd, SHUT_RDWR);
        close();
        emit hungUp(this);
        deleteLater();
        return false;
    }
    return true;
}

// --- server ----------------------------------------------------------------------

IpcServer::IpcServer(const QString& path, QObject* parent, bool restricted)
    : QObject(parent),
      m_path(path.isEmpty() ? QDir::homePath() + "/.config/cortland/cortland.sock" : path),
      m_restricted(restricted) {}

IpcServer::~IpcServer() {
    if (m_fd >= 0) {
        ::shutdown(m_fd, SHUT_RDWR);
        ::close(m_fd);
        ::unlink(QFile::encodeName(m_path).constData());
    }
}

bool IpcServer::listen() {
    const QString dir = QFileInfo(m_path).absolutePath();
    QDir().mkpath(dir);
    ::chmod(QFile::encodeName(dir).constData(), 0700);
    const QByteArray path = QFile::encodeName(m_path);
    ::unlink(path.constData());

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (size_t(path.size()) >= sizeof(addr.sun_path)) {
        qWarning() << "Control socket path is too long:" << m_path;
        return false;
    }
    memcpy(addr.sun_path, path.constData(), size_t(path.size()));
    m_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (m_fd < 0) return false;
    if (::bind(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::chmod(path.constData(), 0600) != 0 || ::listen(m_fd, 16) != 0) {
        qWarning() << "Control socket unavailable:" << m_path << strerror(errno);
        ::close(m_fd);
        m_fd = -1;
        return false;
    }
    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &IpcServer::onAcceptable);
    return true;
}

void IpcServer::onAcceptable() {
    while (true) {
        const int fd = ::accept4(m_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) {
            if (errno == EINTR) continue;
            return;
        }
        // Only this user's processes may drive the terminal.
        ucred cred{};
        socklen_t len = sizeof cred;
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != ::getuid()) {
            ::close(fd);
            continue;
        }
        auto* c = new IpcConnection(fd, this);
        c->setPeerPid(cred.pid);
        c->setRestricted(m_restricted);
        connect(c, &IpcConnection::requestReady, this, &IpcServer::request);
    }
}
