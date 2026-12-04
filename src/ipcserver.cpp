#include "ipcserver.h"

#include <QDir>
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
#include <utility>

namespace {
constexpr qsizetype kMaxRequest = 16 * 1024 * 1024;

QString tooLargeError() {
    return QStringLiteral("Request exceeds maximum size of %1 bytes").arg(kMaxRequest);
}

void setNonBlocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }
} // namespace

// --- connection ------------------------------------------------------------------

IpcConnection::IpcConnection(int fd, QObject* parent, int requestTimeoutMs) : QObject(parent), m_fd(fd) {
    setNonBlocking(fd);
    m_notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &IpcConnection::onReadable);
    // A client that connects and never finishes its request line is dropped,
    // so idle connections can't pile up. Once the request is in, it may wait
    // as long as it needs (an approval, an event stream).
    if (requestTimeoutMs > 0) {
        m_deadline = new QTimer(this);
        m_deadline->setSingleShot(true);
        connect(m_deadline, &QTimer::timeout, this, [this] {
            if (m_gotRequest) return;
            m_gotRequest = true;
            close();
            deleteLater();
        });
        m_deadline->start(requestTimeoutMs);
    }
}

IpcConnection::IpcConnection(std::function<void(const QJsonObject&)> onReply, QObject* parent)
    : QObject(parent), m_replyCallback(std::move(onReply)), m_gotRequest(true) {}

IpcConnection::~IpcConnection() { close(); }

void IpcConnection::close() {
    if (m_fd < 0) return;
    if (m_notifier) m_notifier->setEnabled(false);
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    if (m_writeStall) m_writeStall->stop();
    m_outbox.clear();
    m_outboxOffset = 0;
    ::close(m_fd);
    m_fd = -1;
}

void IpcConnection::onReadable() {
    char buf[4096];
    while (m_fd >= 0) {
        const ssize_t n = ::recv(m_fd, buf, sizeof buf, 0);
        if (n > 0) {
            if (m_gotRequest) continue;  // after the request, input is ignored
            // Only the new bytes can hold the newline: the buffer before them
            // was already searched.
            const char* nl = static_cast<const char*>(memchr(buf, '\n', size_t(n)));
            const qsizetype take = nl ? qsizetype(nl - buf) : qsizetype(n);
            if (m_buffer.size() + take > kMaxRequest) {
                // Refused as soon as it's too long, not once it ends: a client
                // that never sends a newline can't grow the buffer forever.
                m_gotRequest = true;
                reply({{"ok", false}, {"error", tooLargeError()}});
                return;
            }
            m_buffer.append(buf, take);
            if (nl) {
                m_gotRequest = true;
                if (m_deadline) m_deadline->stop();
                const QByteArray line = std::exchange(m_buffer, {});
                emit requestReady(this, line);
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
            if (m_deadline) m_deadline->stop();
            const QByteArray line = std::exchange(m_buffer, {});
            emit requestReady(this, line);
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

bool IpcConnection::flush() {
    while (m_fd >= 0 && pendingWrite() > 0) {
        const ssize_t n =
            ::send(m_fd, m_outbox.constData() + m_outboxOffset, size_t(pendingWrite()), MSG_NOSIGNAL);
        if (n > 0) {
            m_outboxOffset += n;
            if (m_writeStall && m_writeStall->isActive()) m_writeStall->start();  // progress
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        return false;
    }
    if (m_fd < 0) return false;
    if (pendingWrite() == 0) {
        m_outbox.clear();
        m_outboxOffset = 0;
        if (m_writeNotifier) m_writeNotifier->setEnabled(false);
        if (m_writeStall) m_writeStall->stop();
        return true;
    }
    if (m_outboxOffset > (1 << 20)) {
        m_outbox.remove(0, m_outboxOffset);
        m_outboxOffset = 0;
    }
    if (!m_writeNotifier) {
        m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
        connect(m_writeNotifier, &QSocketNotifier::activated, this, &IpcConnection::onWritable);
    }
    m_writeNotifier->setEnabled(true);
    if (!m_writeStall) {
        m_writeStall = new QTimer(this);
        m_writeStall->setSingleShot(true);
        connect(m_writeStall, &QTimer::timeout, this, &IpcConnection::onWriteStalled);
    }
    if (!m_writeStall->isActive()) m_writeStall->start(m_writeTimeoutMs);
    return true;
}

bool IpcConnection::writeAll(const QByteArray& data) {
    if (m_fd < 0) return false;
    m_outbox.append(data);
    return flush();
}

void IpcConnection::onWritable() {
    const bool ok = flush();
    if (m_replied) {
        if (!ok || pendingWrite() == 0) finish();
    } else if (!ok) {
        drop();
    }
}

void IpcConnection::onWriteStalled() {
    // Nothing read for the whole timeout.
    if (m_replied) finish();
    else drop();
}

void IpcConnection::finish() {
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    if (m_writeStall) m_writeStall->stop();
    close();
    deleteLater();
}

void IpcConnection::drop() {
    if (m_fd < 0) return;
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    if (m_writeStall) m_writeStall->stop();
    ::shutdown(m_fd, SHUT_RDWR);
    close();
    emit hungUp(this);
    deleteLater();
}

void IpcConnection::reply(const QJsonObject& response) {
    if (m_replied) return;
    m_replied = true;
    if (m_replyCallback) {
        auto cb = std::exchange(m_replyCallback, nullptr);
        cb(response);
        deleteLater();
        return;
    }
    if (m_hangupTimer) m_hangupTimer->stop();
    if (m_notifier) m_notifier->setEnabled(false);  // nothing more to read
    if (m_fd < 0 || !writeAll(QJsonDocument(response).toJson(QJsonDocument::Compact) + '\n') ||
        pendingWrite() == 0) {
        finish();
    }
    // Otherwise onWritable finishes once the client has read it all.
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

bool IpcConnection::peerGone() const {
    if (closed()) return true;
    if (m_fd < 0) return false;  // answered through a reply callback
    pollfd p{m_fd, 0, 0};
    return ::poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR));
}

bool IpcConnection::beginStream() {
    if (m_fd < 0) return false;
    m_streaming = true;
    // Keep reading (and discarding) so EOF ends the subscription.
    m_notifier->setEnabled(true);
    return true;
}

bool IpcConnection::streamLine(const QJsonObject& event) {
    if (m_fd < 0 || m_replied) return false;
    // A subscriber that falls too far behind is dropped rather than allowed
    // to hold memory (or, before, the whole GUI thread) for every event.
    const QByteArray line = QJsonDocument(event).toJson(QJsonDocument::Compact) + '\n';
    if (pendingWrite() + line.size() > kMaxStreamBacklog || !writeAll(line)) {
        drop();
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
        // A bounded number at once: each holds a descriptor and a buffer.
        if (m_connections >= m_maxConnections) {
            ::close(fd);
            continue;
        }
        auto* c = new IpcConnection(fd, this, m_requestTimeoutMs);
        ++m_connections;
        connect(c, &QObject::destroyed, this, [this] { --m_connections; });
        c->setPeerPid(cred.pid);
        c->setRestricted(m_restricted);
        connect(c, &IpcConnection::requestReady, this, &IpcServer::request);
    }
}
