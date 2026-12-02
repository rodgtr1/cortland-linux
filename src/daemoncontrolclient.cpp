#include "daemoncontrolclient.h"

#include "daemonpty.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QSocketNotifier>
#include <QTimer>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

int connectUnixBounded(const QString& path, int timeoutMs, QString& errOut, bool* timedOutOut = nullptr) {
    if (timedOutOut) *timedOutOut = false;
    const QByteArray encoded = QFile::encodeName(path);
    sockaddr_un addr{};
    if (encoded.size() >= qsizetype(sizeof(addr.sun_path))) {
        errOut = QStringLiteral("daemon socket path too long");
        return -1;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        errOut = QString::fromLocal8Bit(std::strerror(errno));
        return -1;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        errOut = QString::fromLocal8Bit(std::strerror(errno));
        ::close(fd);
        return -1;
    }
    if (rc < 0) {
        pollfd p{fd, POLLOUT, 0};
        const int prc = ::poll(&p, 1, timeoutMs);
        if (prc <= 0) {
            if (prc == 0 && timedOutOut) *timedOutOut = true;
            errOut = QStringLiteral("connect to cortlandd timed out");
            ::close(fd);
            return -1;
        }
        int soErr = 0;
        socklen_t len = sizeof(soErr);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
            errOut = QString::fromLocal8Bit(std::strerror(soErr ? soErr : errno));
            ::close(fd);
            return -1;
        }
    }
    return fd;
}

bool readFrameSyncBuf(int fd, QByteArray& inbuf, cortlandd::Frame& out, int timeoutMs, bool* timedOutOut = nullptr) {
    if (timedOutOut) *timedOutOut = false;
    QElapsedTimer timer;
    timer.start();
    while (true) {
        const cortlandd::DecodeResult r = cortlandd::decodeFrame(inbuf, out);
        if (r == cortlandd::DecodeResult::Ok) return true;
        if (r == cortlandd::DecodeResult::Invalid) return false;
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) {
            if (timedOutOut) *timedOutOut = true;
            return false;
        }
        pollfd p{fd, POLLIN, 0};
        const int prc = ::poll(&p, 1, remaining);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) {
            if (timedOutOut) *timedOutOut = true;
            return false;
        }
        char buf[65536];
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n > 0) {
            inbuf.append(buf, n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return false;
    }
}

} // namespace

DaemonControlClient::DaemonControlClient(QObject* parent) : QObject(parent) {}

DaemonControlClient::~DaemonControlClient() { detach(); }

bool DaemonControlClient::attach(const QString& daemonSocketPath, const QString& controlSocketPath,
                                 bool sessionAutoApprove, int timeoutMs) {
    detach();
    m_detaching = false;
    return attachInternal(daemonSocketPath, controlSocketPath, sessionAutoApprove, timeoutMs);
}

bool DaemonControlClient::attachInternal(const QString& daemonSocketPath, const QString& controlSocketPath,
                                         bool sessionAutoApprove, int timeoutMs) {
    closeSocket();
    m_attached = false;
    m_ownsControlSocket = false;
    m_alreadyAttached = false;
    m_timedOut = false;
    m_daemonSocketPath = daemonSocketPath;
    m_controlSocketPath = controlSocketPath;
    m_sessionAutoApprove = sessionAutoApprove;
    m_lastError.clear();
    m_snapshot = QJsonObject{};

    const int budget = std::max(100, timeoutMs);
    QElapsedTimer clock;
    clock.start();
    auto remaining = [&] { return std::max(1, budget - int(clock.elapsed())); };

    QString connErr;
    bool stepTimedOut = false;
    const int fd = connectUnixBounded(daemonSocketPath, remaining(), connErr, &stepTimedOut);
    if (fd < 0) {
        m_timedOut = stepTimedOut;
        m_lastError = connErr;
        return false;
    }

    QByteArray inbuf;
    auto fail = [&](const QString& reason, bool timedOut = false) -> bool {
        m_timedOut = timedOut;
        m_lastError = reason;
        ::close(fd);
        return false;
    };

    // 1. Handshake (v2).
    const QByteArray hello = cortlandd::encodeHello(cortlandd::kProtocolVersion);
    if (!cortlandd::writeAllFd(fd, hello.constData(), hello.size(), remaining()))
        return fail(QStringLiteral("failed to send Hello"), clock.elapsed() >= budget);

    cortlandd::Frame helloAck;
    if (!readFrameSyncBuf(fd, inbuf, helloAck, remaining(), &stepTimedOut) || helloAck.type != cortlandd::FrameType::HelloAck)
        return fail(QStringLiteral("did not receive HelloAck"), stepTimedOut);

    uint32_t serverVersion = 0;
    bool ok = false;
    QString hsErr, serverBuild;
    if (!cortlandd::decodeHelloAck(helloAck.payload, serverVersion, ok, hsErr, &serverBuild) || !ok || serverVersion < 2)
        return fail(hsErr.isEmpty() ? QStringLiteral("incompatible cortlandd version") : hsErr);

    // 2. WindowAttach with bounded timeout. Step-1 v2 cortlandd replies with
    //    FrameType::Error("unknown frame type") and leaves the connection open;
    //    we treat any non-WindowAttachAck frame, error, or EOF as unsupported
    //    and close cleanly so the GUI falls back to in-process IPC. On timeout
    //    against a live daemon, m_timedOut is set so the caller can keep the
    //    daemon as control-socket owner and retry in the background.
    QJsonObject req{{QStringLiteral("sessionAutoApprove"), sessionAutoApprove}};
    if (!controlSocketPath.isEmpty()) req[QStringLiteral("controlSocketPath")] = controlSocketPath;
    req[QStringLiteral("windowEnv")] =
        QJsonArray::fromStringList(QProcessEnvironment::systemEnvironment().toStringList());
    if (m_initialTasksProvider) {
        const QJsonObject init = m_initialTasksProvider();
        if (init.value(QStringLiteral("tasks")).isArray() && !init.value(QStringLiteral("tasks")).toArray().isEmpty()) {
            req[QStringLiteral("initialTasks")] = init.value(QStringLiteral("tasks")).toArray();
        }
        if (init.value(QStringLiteral("parentOf")).isObject() &&
            !init.value(QStringLiteral("parentOf")).toObject().isEmpty()) {
            req[QStringLiteral("initialParentOf")] = init.value(QStringLiteral("parentOf")).toObject();
        }
    }
    const QByteArray attachFrame = cortlandd::encodeJsonFrame(cortlandd::FrameType::WindowAttach, req);
    if (!cortlandd::writeAllFd(fd, attachFrame.constData(), attachFrame.size(), remaining()))
        return fail(QStringLiteral("failed to send WindowAttach"), clock.elapsed() >= budget);

    cortlandd::Frame ack;
    if (!readFrameSyncBuf(fd, inbuf, ack, remaining(), &stepTimedOut))
        return fail(QStringLiteral("timed out or closed waiting for WindowAttachAck"), stepTimedOut);
    if (ack.type == cortlandd::FrameType::Error)
        return fail(QString::fromUtf8(ack.payload));
    if (ack.type != cortlandd::FrameType::WindowAttachAck)
        return fail(QStringLiteral("unexpected frame in response to WindowAttach"));

    const QJsonObject ackObj = QJsonDocument::fromJson(ack.payload).object();
    if (!ackObj.value(QStringLiteral("ok")).toBool(false)) {
        m_alreadyAttached = ackObj.value(QStringLiteral("already_attached")).toBool(false);
        return fail(ackObj.value(QStringLiteral("error")).toString(QStringLiteral("WindowAttach rejected")));
    }
    if (!ackObj.value(QStringLiteral("ownsControlSocket")).toBool(false))
        return fail(QStringLiteral("cortlandd does not own control socket"));

    m_fd = fd;
    m_inbuf = std::move(inbuf);
    m_attached = true;
    m_ownsControlSocket = true;
    m_snapshot = ackObj.value(QStringLiteral("snapshot")).toObject();
    startAsyncIO();
    return true;
}

void DaemonControlClient::detach() {
    m_detaching = true;
    if (m_reconnectTimer) {
        m_reconnectTimer->stop();
        delete m_reconnectTimer;
        m_reconnectTimer = nullptr;
    }
    closeSocket();
    m_attached = false;
    m_ownsControlSocket = false;
    m_alreadyAttached = false;
}

void DaemonControlClient::sendWindowUpdate(const QJsonObject& update) {
    if (m_fd < 0 || !m_attached) return;
    sendAsync(cortlandd::encodeJsonFrame(cortlandd::FrameType::WindowUpdate, update));
}

void DaemonControlClient::sendForwardResponse(int reqId, const QJsonObject& response) {
    if (m_fd < 0 || !m_attached) return;
    sendAsync(cortlandd::encodeJsonFrame(cortlandd::FrameType::ForwardResponse,
                                         {{QStringLiteral("reqId"), reqId}, {QStringLiteral("response"), response}}));
}

void DaemonControlClient::startAsyncIO() {
    ::fcntl(m_fd, F_SETFL, ::fcntl(m_fd, F_GETFL) | O_NONBLOCK);
    m_readNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_readNotifier, &QSocketNotifier::activated, this, &DaemonControlClient::onReadable);
    m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
    m_writeNotifier->setEnabled(false);
    connect(m_writeNotifier, &QSocketNotifier::activated, this, &DaemonControlClient::onWritable);
    if (!m_inbuf.isEmpty()) QTimer::singleShot(0, this, &DaemonControlClient::drainBufferedFrames);
}

void DaemonControlClient::drainBufferedFrames() {
    while (m_fd >= 0) {
        cortlandd::Frame f;
        const cortlandd::DecodeResult r = cortlandd::decodeFrame(m_inbuf, f);
        if (r == cortlandd::DecodeResult::NeedMore) break;
        if (r == cortlandd::DecodeResult::Invalid) {
            closeSocket();
            beginReconnect();
            return;
        }
        processFrame(f);
    }
}

void DaemonControlClient::processFrame(const cortlandd::Frame& frame) {
    if (frame.type == cortlandd::FrameType::StateEvent) {
        const QJsonObject obj = QJsonDocument::fromJson(frame.payload).object();
        if (!obj.isEmpty()) emit stateEvent(obj);
        return;
    }
    if (frame.type == cortlandd::FrameType::ForwardRequest) {
        const QJsonObject obj = QJsonDocument::fromJson(frame.payload).object();
        const int reqId = obj.value(QStringLiteral("reqId")).toInt();
        const bool restricted = obj.value(QStringLiteral("restricted")).toBool(false);
        const qint64 peerPid = qint64(obj.value(QStringLiteral("peerPid")).toInteger(0));
        const QString callerPane = obj.value(QStringLiteral("callerPane")).toString();
        const QJsonObject request = obj.value(QStringLiteral("request")).toObject();
        emit forwardRequest(reqId, restricted, peerPid, callerPane, request);
        return;
    }
}

bool DaemonControlClient::sendAsync(const QByteArray& encoded) {
    if (m_fd < 0 || encoded.isEmpty()) return false;
    const qsizetype pending = m_outbox.size() - m_outboxOffset;
    if (pending == 0) {
        qsizetype written = 0;
        while (written < encoded.size()) {
            const ssize_t n = ::send(m_fd, encoded.constData() + written, size_t(encoded.size() - written), MSG_NOSIGNAL);
            if (n > 0) {
                written += n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            closeSocket();
            beginReconnect();
            return false;
        }
        if (written == encoded.size()) return true;
        m_outbox.append(encoded.constData() + written, encoded.size() - written);
        if (m_writeNotifier) m_writeNotifier->setEnabled(true);
        return true;
    }
    m_outbox.append(encoded);
    if (m_writeNotifier) m_writeNotifier->setEnabled(true);
    return true;
}

void DaemonControlClient::onReadable() {
    char buf[65536];
    while (m_fd >= 0) {
        const ssize_t n = ::recv(m_fd, buf, sizeof buf, 0);
        if (n > 0) {
            m_inbuf.append(buf, n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        closeSocket();
        beginReconnect();
        return;
    }
    drainBufferedFrames();
}

void DaemonControlClient::onWritable() { flushOutbox(); }

void DaemonControlClient::flushOutbox() {
    while (m_fd >= 0 && m_outboxOffset < m_outbox.size()) {
        const qsizetype left = m_outbox.size() - m_outboxOffset;
        const ssize_t n = ::send(m_fd, m_outbox.constData() + m_outboxOffset, size_t(left), MSG_NOSIGNAL);
        if (n > 0) {
            m_outboxOffset += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        closeSocket();
        beginReconnect();
        return;
    }
    m_outbox.clear();
    m_outboxOffset = 0;
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
}

void DaemonControlClient::closeSocket() {
    if (m_readNotifier) {
        m_readNotifier->setEnabled(false);
        delete m_readNotifier;
        m_readNotifier = nullptr;
    }
    if (m_writeNotifier) {
        m_writeNotifier->setEnabled(false);
        delete m_writeNotifier;
        m_writeNotifier = nullptr;
    }
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    m_inbuf.clear();
    m_outbox.clear();
    m_outboxOffset = 0;
}

bool DaemonControlClient::isControlSocketAlive(const QString& controlSocketPath) {
    const QByteArray encoded = QFile::encodeName(controlSocketPath);
    sockaddr_un addr{};
    if (encoded.isEmpty() || encoded.size() >= qsizetype(sizeof(addr.sun_path))) return false;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    const int err = errno;
    ::close(fd);
    return rc == 0 || err == EINPROGRESS;
}

void DaemonControlClient::startBackgroundAttach(const QString& daemonSocketPath, const QString& controlSocketPath,
                                                bool sessionAutoApprove) {
    detach();
    m_detaching = false;
    m_daemonSocketPath = daemonSocketPath;
    m_controlSocketPath = controlSocketPath;
    m_sessionAutoApprove = sessionAutoApprove;
    m_attached = false;
    m_ownsControlSocket = false;
    m_alreadyAttached = false;
    m_reconnectDeadline.start();
    m_reconnectBackoffMs = 30;
    if (!m_reconnectTimer) {
        m_reconnectTimer = new QTimer(this);
        m_reconnectTimer->setSingleShot(true);
        connect(m_reconnectTimer, &QTimer::timeout, this, &DaemonControlClient::attemptReconnect);
    }
    m_reconnectTimer->start(m_reconnectBackoffMs);
}

void DaemonControlClient::beginReconnect() {
    if (m_detaching || !m_attached) return;
    m_attached = false;
    m_reconnectDeadline.start();
    m_reconnectBackoffMs = 30;
    if (!m_reconnectTimer) {
        m_reconnectTimer = new QTimer(this);
        m_reconnectTimer->setSingleShot(true);
        connect(m_reconnectTimer, &QTimer::timeout, this, &DaemonControlClient::attemptReconnect);
    }
    m_reconnectTimer->start(m_reconnectBackoffMs);
}

bool DaemonControlClient::attemptRestartAndReattach(int timeoutMs) {
    if (m_detaching || m_daemonSocketPath.isEmpty()) return false;
    QString err;
    if (!DaemonPty::ensureDaemonRunning(m_daemonSocketPath, &err)) {
        m_lastError = err.isEmpty() ? QStringLiteral("failed to restart cortlandd") : err;
        return false;
    }
    if (!attach(m_daemonSocketPath, m_controlSocketPath, m_sessionAutoApprove, timeoutMs)) {
        return false;
    }
    emit reattached(m_snapshot);
    return true;
}

void DaemonControlClient::attemptReconnect() {
    if (m_detaching) return;
    if (attachInternal(m_daemonSocketPath, m_controlSocketPath, m_sessionAutoApprove, 500)) {
        if (m_reconnectTimer) {
            m_reconnectTimer->stop();
            m_reconnectTimer->deleteLater();
            m_reconnectTimer = nullptr;
        }
        emit reattached(m_snapshot);
        return;
    }
    if (m_alreadyAttached) {
        if (m_reconnectTimer) {
            m_reconnectTimer->stop();
            m_reconnectTimer->deleteLater();
            m_reconnectTimer = nullptr;
        }
        emit disconnected();
        return;
    }
    if (m_reconnectDeadline.elapsed() >= m_reconnectTimeoutMs) {
        if (!m_controlSocketPath.isEmpty() && isControlSocketAlive(m_controlSocketPath)) {
            // Daemon still owns the live control socket; keep retrying in the
            // background instead of falling back and stealing cortland.sock.
            m_reconnectDeadline.start();
            m_reconnectBackoffMs = 500;
            if (m_reconnectTimer) m_reconnectTimer->start(m_reconnectBackoffMs);
            return;
        }
        if (m_reconnectTimer) {
            m_reconnectTimer->stop();
            m_reconnectTimer->deleteLater();
            m_reconnectTimer = nullptr;
        }
        emit disconnected();
        return;
    }
    m_reconnectBackoffMs = std::min(500, m_reconnectBackoffMs * 2);
    if (m_reconnectTimer) m_reconnectTimer->start(m_reconnectBackoffMs);
}
