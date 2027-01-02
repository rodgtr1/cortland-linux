#pragma once

#include "buildid.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QtEndian>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <poll.h>
#include <pwd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace cortlandd {

inline constexpr uint32_t kMinProtocolVersion = 1;
inline constexpr uint32_t kProtocolVersion = 2;
inline constexpr uint32_t kMaxFrameSize = 16u * 1024u * 1024u;
inline constexpr qsizetype kDefaultReplayCapacity = 4 * 1024 * 1024;  // 4 MiB
inline constexpr int kDefaultIdleTimeoutMs = 30000;                    // 30 s
inline constexpr int kDefaultExitedRetentionMs = 24 * 60 * 60 * 1000;  // 24 h
inline constexpr int kMaxRetainedExitedSessions = 64;
inline constexpr qsizetype kReplayChunkSize = 64 * 1024;               // 64 KiB
inline constexpr qsizetype kMaxUnixSocketPathBytes = 107;              // sizeof(sockaddr_un::sun_path) - 1
inline constexpr qint64 kMaxLogFileBytes = 1024 * 1024;                // 1 MiB

inline QString logFilePath() {
    const QString stateHome = qEnvironmentVariable("XDG_STATE_HOME");
    const QString base = stateHome.isEmpty() ? (QDir::homePath() + QStringLiteral("/.local/state")) : stateHome;
    return QDir::cleanPath(base + QStringLiteral("/cortland/cortlandd.log"));
}

inline void logMessage(const QString& source, const QString& message) {
    const QString path = logFilePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFileInfo fi(path);
    if (fi.exists() && fi.size() >= kMaxLogFileBytes) {
        const QString rotated = path + QStringLiteral(".1");
        QFile::remove(rotated);
        QFile::rename(path, rotated);
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append)) return;
    const QString line = QStringLiteral("%1 [pid=%2] [%3] %4\n")
                             .arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs))
                             .arg(::getpid())
                             .arg(source, message);
    f.write(line.toUtf8());
}

enum class FrameType : uint8_t {
    Hello = 0x01,
    HelloAck = 0x02,
    Spawn = 0x03,
    Spawned = 0x04,
    Attach = 0x05,
    Attached = 0x06,
    Input = 0x07,
    Output = 0x08,
    Resize = 0x09,
    Kill = 0x0A,
    Exited = 0x0B,
    ReplayDone = 0x0C,
    KillAll = 0x0D,
    Ack = 0x0E,
    List = 0x0F,
    SessionList = 0x10,
    HandoffRequest = 0x11,
    HandoffBegin = 0x12,
    HandoffSession = 0x13,
    HandoffReplay = 0x14,
    HandoffEnd = 0x15,
    HandoffCommit = 0x16,
    HandoffAck = 0x17,
    HandoffState = 0x18,  // Step 2b: optional tasks/mail/outbox/windowEnv state before HandoffEnd
    // Milestone 2: Window control channel (protocol v2 additive frames).
    WindowAttach = 0x20,
    WindowAttachAck = 0x21,
    StateEvent = 0x22,
    WindowUpdate = 0x23,
    ForwardRequest = 0x24,
    ForwardResponse = 0x25,
    // Milestone 3 (Step 3b): Remote workspace file/search/git/watch RPCs (protocol v2 additive frames).
    FsRequest = 0x30,
    FsResponse = 0x31,
    FsCancel = 0x32,
    FsWatch = 0x33,
    FsEvent = 0x34,
    Error = 0x7F,
};

struct Frame {
    FrameType type = FrameType::Error;
    QByteArray payload;
};

enum class DecodeResult {
    NeedMore,
    Ok,
    Invalid,
};

inline QByteArray encodeFrame(FrameType type, const char* data, qsizetype len) {
    const uint32_t bodyLen = uint32_t(1 + len);
    QByteArray out;
    out.resize(5 + len);
    qToBigEndian<uint32_t>(bodyLen, reinterpret_cast<uchar*>(out.data()));
    out[4] = char(uint8_t(type));
    if (len > 0 && data) memcpy(out.data() + 5, data, size_t(len));
    return out;
}

inline QByteArray encodeFrame(FrameType type, const QByteArray& payload = {}) {
    return encodeFrame(type, payload.constData(), payload.size());
}

inline QByteArray encodeJsonFrame(FrameType type, const QJsonObject& obj) {
    return encodeFrame(type, QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

inline DecodeResult decodeFrame(QByteArray& buffer, Frame& out) {
    if (buffer.size() < 4) return DecodeResult::NeedMore;
    const uint32_t bodyLen = qFromBigEndian<uint32_t>(reinterpret_cast<const uchar*>(buffer.constData()));
    if (bodyLen < 1 || bodyLen > kMaxFrameSize) return DecodeResult::Invalid;
    const qsizetype totalLen = 4 + qsizetype(bodyLen);
    if (buffer.size() < totalLen) return DecodeResult::NeedMore;
    out.type = static_cast<FrameType>(uint8_t(buffer[4]));
    out.payload = buffer.mid(5, qsizetype(bodyLen) - 1);
    buffer.remove(0, totalLen);
    return DecodeResult::Ok;
}

inline QByteArray encodeHello(uint32_t version = kProtocolVersion) {
    QByteArray payload(4, Qt::Uninitialized);
    qToBigEndian<uint32_t>(version, reinterpret_cast<uchar*>(payload.data()));
    return encodeFrame(FrameType::Hello, payload);
}

inline bool decodeHello(const QByteArray& payload, uint32_t& version) {
    if (payload.size() != 4) return false;
    version = qFromBigEndian<uint32_t>(reinterpret_cast<const uchar*>(payload.constData()));
    return true;
}

inline QByteArray encodeHelloAck(uint32_t serverVersion, bool ok, const QString& error = {},
                                 const QString& serverBuildId = {}) {
    const QByteArray tail = ok ? serverBuildId.toUtf8() : error.toUtf8();
    QByteArray payload;
    payload.resize(5 + tail.size());
    qToBigEndian<uint32_t>(serverVersion, reinterpret_cast<uchar*>(payload.data()));
    payload[4] = ok ? 1 : 0;
    if (!tail.isEmpty()) memcpy(payload.data() + 5, tail.constData(), size_t(tail.size()));
    return encodeFrame(FrameType::HelloAck, payload);
}

inline bool decodeHelloAck(const QByteArray& payload, uint32_t& serverVersion, bool& ok, QString& error,
                           QString* serverBuildId = nullptr) {
    if (payload.size() < 5) return false;
    serverVersion = qFromBigEndian<uint32_t>(reinterpret_cast<const uchar*>(payload.constData()));
    ok = payload[4] != 0;
    const QString tail = payload.size() > 5 ? QString::fromUtf8(payload.constData() + 5, payload.size() - 5) : QString();
    if (ok) {
        error.clear();
        if (serverBuildId) *serverBuildId = tail;
    } else {
        error = tail;
        if (serverBuildId) serverBuildId->clear();
    }
    return true;
}

inline bool writeAllFd(int fd, const char* data, qsizetype len, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    qsizetype sent = 0;
    while (sent < len) {
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) return false;
        pollfd p{fd, POLLOUT, 0};
        const int prc = ::poll(&p, 1, remaining);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) return false;
        const ssize_t n = ::send(fd, data + sent, size_t(len - sent), MSG_NOSIGNAL);
        if (n > 0) {
            sent += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return false;
    }
    return true;
}

inline bool readExactFd(int fd, char* dst, qsizetype len, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    qsizetype got = 0;
    while (got < len) {
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) return false;
        pollfd p{fd, POLLIN, 0};
        const int prc = ::poll(&p, 1, remaining);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) return false;
        const ssize_t n = ::recv(fd, dst + got, size_t(len - got), 0);
        if (n > 0) {
            got += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return false;
    }
    return true;
}

inline bool readFrameExactFd(int fd, Frame& out, int timeoutMs) {
    uchar hdr[4];
    if (!readExactFd(fd, reinterpret_cast<char*>(hdr), 4, timeoutMs)) return false;
    const uint32_t bodyLen = qFromBigEndian<uint32_t>(hdr);
    if (bodyLen < 1 || bodyLen > kMaxFrameSize) return false;
    QByteArray body;
    body.resize(qsizetype(bodyLen));
    if (!readExactFd(fd, body.data(), qsizetype(bodyLen), timeoutMs)) return false;
    out.type = static_cast<FrameType>(uint8_t(body[0]));
    out.payload = body.mid(1);
    return true;
}

// Sends `count` file descriptors (1..4) accompanied by a 1-byte marker over a
// Unix stream socket via SCM_RIGHTS.
inline bool sendFds(int sockFd, const int* fds, int count, int timeoutMs) {
    if (count <= 0 || count > 4) return false;
    char marker = 'F';
    iovec iov{&marker, 1};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 4)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * size_t(count));
    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * size_t(count));
    std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * size_t(count));

    QElapsedTimer timer;
    timer.start();
    while (true) {
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) return false;
        pollfd p{sockFd, POLLOUT, 0};
        const int prc = ::poll(&p, 1, remaining);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) return false;
        const ssize_t n = ::sendmsg(sockFd, &msg, MSG_NOSIGNAL);
        if (n == 1) return true;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return false;
    }
}

// Receives `expectedCount` file descriptors (1..4) and the 1-byte marker sent
// by sendFds(). Sets FD_CLOEXEC on received fds.
inline bool recvFds(int sockFd, int* outFds, int expectedCount, int timeoutMs) {
    if (expectedCount <= 0 || expectedCount > 4) return false;
    for (int i = 0; i < expectedCount; ++i) outFds[i] = -1;
    char marker = 0;
    iovec iov{&marker, 1};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 4)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    QElapsedTimer timer;
    timer.start();
    while (true) {
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) return false;
        pollfd p{sockFd, POLLIN, 0};
        const int prc = ::poll(&p, 1, remaining);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) return false;
        const ssize_t n = ::recvmsg(sockFd, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n != 1 || marker != 'F') return false;
        int got = 0;
        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                const size_t dataBytes = cmsg->cmsg_len >= CMSG_LEN(0) ? size_t(cmsg->cmsg_len - CMSG_LEN(0)) : 0;
                const int nFds = int(dataBytes / sizeof(int));
                const int* src = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
                for (int i = 0; i < nFds; ++i) {
                    if (got < expectedCount) outFds[got++] = src[i];
                    else ::close(src[i]);
                }
            }
        }
        if (got != expectedCount) {
            for (int i = 0; i < got; ++i) {
                if (outFds[i] >= 0) ::close(outFds[i]);
                outFds[i] = -1;
            }
            return false;
        }
        return true;
    }
}

inline QByteArray encodeResize(int cols, int rows, int pixelWidth, int pixelHeight) {
    QByteArray payload(8, Qt::Uninitialized);
    uchar* p = reinterpret_cast<uchar*>(payload.data());
    qToBigEndian<uint16_t>(uint16_t(std::clamp(cols, 0, 65535)), p);
    qToBigEndian<uint16_t>(uint16_t(std::clamp(rows, 0, 65535)), p + 2);
    qToBigEndian<uint16_t>(uint16_t(std::clamp(pixelWidth, 0, 65535)), p + 4);
    qToBigEndian<uint16_t>(uint16_t(std::clamp(pixelHeight, 0, 65535)), p + 6);
    return encodeFrame(FrameType::Resize, payload);
}

inline bool decodeResize(const QByteArray& payload, int& cols, int& rows, int& pixelWidth, int& pixelHeight) {
    if (payload.size() != 8) return false;
    const uchar* p = reinterpret_cast<const uchar*>(payload.constData());
    cols = qFromBigEndian<uint16_t>(p);
    rows = qFromBigEndian<uint16_t>(p + 2);
    pixelWidth = qFromBigEndian<uint16_t>(p + 4);
    pixelHeight = qFromBigEndian<uint16_t>(p + 6);
    return true;
}

inline QByteArray encodeExited(int exitCode) {
    QByteArray payload(4, Qt::Uninitialized);
    qToBigEndian<int32_t>(int32_t(exitCode), reinterpret_cast<uchar*>(payload.data()));
    return encodeFrame(FrameType::Exited, payload);
}

inline bool decodeExited(const QByteArray& payload, int& exitCode) {
    if (payload.size() != 4) return false;
    exitCode = int(qFromBigEndian<int32_t>(reinterpret_cast<const uchar*>(payload.constData())));
    return true;
}

// True when the process on the other end of the connected Unix socket `fd`
// runs as `uid` (SO_PEERCRED). Clients use it to refuse a socket some other
// user bound at a path they expected to be cortlandd's.
inline bool peerUidMatches(int fd, uid_t uid = ::getuid()) {
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred)) return false;
    return cred.uid == uid;
}

inline QString defaultControlSocketPath(const QString& socketEnv = qEnvironmentVariable("CORTLAND_SOCKET_PATH")) {
    if (!socketEnv.isEmpty()) return socketEnv;
    return QDir::cleanPath(QDir::homePath() + QStringLiteral("/.config/cortland/cortland.sock"));
}

// In a folder of its own beside the control socket, named after it:
// cortland.sock → cortland-sandbox/cortland.sock, cortland-dev.sock →
// cortland-dev-sandbox/cortland-dev.sock. Sandboxes mount that folder (never
// the control socket's), so a socket bound again there in a takeover is
// still reached, and the real one beside it never is (Sandbox::buildArgs).
// The window (Automation::sandboxSocketPath) and cortlandd must agree, or a
// sandboxed pane finds nothing at its socket path.
inline QString sandboxControlSocketPath(const QString& controlSocketPath) {
    if (controlSocketPath.isEmpty()) return {};
    const QFileInfo main(controlSocketPath);
    return QDir::cleanPath(main.absolutePath() + QLatin1Char('/') + main.completeBaseName() +
                           QStringLiteral("-sandbox/") + main.fileName());
}

// This account's home folder, whatever HOME says.
inline QString accountHomePath() {
    const passwd* pw = ::getpwuid(::getuid());
    return pw && pw->pw_dir ? QFile::decodeName(pw->pw_dir) : QString();
}

// $XDG_RUNTIME_DIR/cortland/cortlandd.sock, else /tmp/cortland-<uid>/cortlandd.sock.
// Every Cortland of the account finds that one, so a dev build given only a HOME
// of its own would take over the real cortlandd and its sessions. In the
// account's shared folders, such a HOME gets a socket named after it instead.
// An XDG_RUNTIME_DIR elsewhere is private already.
inline QString defaultSocketPath(const QString& daemonSocketEnv = qEnvironmentVariable("CORTLAND_DAEMON_SOCKET"),
                                 const QString& xdgRuntimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR"),
                                 const QString& home = QDir::homePath(),
                                 const QString& accountHome = accountHomePath()) {
    if (!daemonSocketEnv.isEmpty()) return daemonSocketEnv;
    // Links resolved: /home may be one to /var/home.
    const auto real = [](const QString& p) {
        const QString canonical = QFileInfo(p).canonicalFilePath();
        return canonical.isEmpty() ? QDir::cleanPath(p) : canonical;
    };
    const quint64 uid = ::getuid();
    const QString folder = xdgRuntimeDir.isEmpty() ? QStringLiteral("/tmp/cortland-%1").arg(uid)
                                                   : QDir::cleanPath(xdgRuntimeDir + QStringLiteral("/cortland"));
    const bool shared = xdgRuntimeDir.isEmpty() || real(xdgRuntimeDir) == QStringLiteral("/run/user/%1").arg(uid);
    if (shared && !home.isEmpty() && !accountHome.isEmpty() && real(home) != real(accountHome)) {
        const QByteArray hash =
            QCryptographicHash::hash(QFile::encodeName(real(home)), QCryptographicHash::Sha256).toHex().left(12);
        return folder + QStringLiteral("/home-%1.sock").arg(QString::fromLatin1(hash));
    }
    return folder + QStringLiteral("/cortlandd.sock");
}

// Resolves the cortlandd socket path for a Cortland instance whose control
// socket is `controlSocketPath`:
//   1. Explicit CORTLAND_DAEMON_SOCKET always wins.
//   2. If `controlSocketPath` is non-empty and differs from the default
//      (~/.config/cortland/cortland.sock), derive a sibling daemon socket in
//      the same directory (<stem>-cortlandd.sock, shortened if needed to stay
//      within AF_UNIX's 108-byte sun_path limit) so dev and --script instances
//      never share the user's real cortlandd.
//   3. Otherwise use defaultSocketPath().
inline QString resolveSocketPath(const QString& controlSocketPath = {},
                                 const QString& daemonSocketEnv = qEnvironmentVariable("CORTLAND_DAEMON_SOCKET"),
                                 const QString& defaultControlSocket = QDir::homePath() +
                                                                       QStringLiteral("/.config/cortland/cortland.sock"),
                                 const QString& xdgRuntimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR"),
                                 const QString& home = QDir::homePath(),
                                 const QString& accountHome = accountHomePath()) {
    if (!daemonSocketEnv.isEmpty()) return daemonSocketEnv;
    const auto normalize = [](const QString& p) { return QDir::cleanPath(QFileInfo(p).absoluteFilePath()); };
    if (!controlSocketPath.isEmpty() && normalize(controlSocketPath) != normalize(defaultControlSocket)) {
        const QFileInfo fi(normalize(controlSocketPath));
        const QString dir = fi.absolutePath();
        const QString stem = fi.completeBaseName().isEmpty() ? fi.fileName() : fi.completeBaseName();
        const QString sibling = QDir::cleanPath(dir + QLatin1Char('/') + stem + QStringLiteral("-cortlandd.sock"));
        if (QFile::encodeName(sibling).size() <= kMaxUnixSocketPathBytes) return sibling;
        const QString shortSibling = QDir::cleanPath(dir + QStringLiteral("/d.sock"));
        if (QFile::encodeName(shortSibling).size() <= kMaxUnixSocketPathBytes) return shortSibling;
        const QByteArray hash =
            QCryptographicHash::hash(QFile::encodeName(normalize(controlSocketPath)), QCryptographicHash::Sha256)
                .toHex()
                .left(12);
        // Under the per-user 0700 directory, never loose in /tmp where another
        // user could bind the name first.
        return QStringLiteral("/tmp/cortland-%1/cortlandd-%2.sock")
            .arg(quint64(::getuid()))
            .arg(QString::fromLatin1(hash));
    }
    return defaultSocketPath(daemonSocketEnv, xdgRuntimeDir, home, accountHome);
}

// Bounded FIFO ring buffer of raw PTY output bytes kept per daemon session.
//
// Known limitation: state older than the ring buffer capacity is evicted and
// lost on replay. If a detached program prints more than `capacity` bytes,
// earlier scrollback and terminal mode transitions (e.g. alternate screen or
// palette changes emitted before the retained window) will not be replayed.
// A replay whose oldest bytes were dropped can start inside an escape
// sequence or a UTF-8 character. Prefix CAN (0x18), which returns a VT parser
// to its ground state, and drop leading UTF-8 continuation bytes, so the
// replay starts cleanly. `wrapped` false returns `replay` unchanged.
inline QByteArray cleanReplayStart(const QByteArray& replay, bool wrapped) {
    if (!wrapped || replay.isEmpty()) return replay;
    qsizetype skip = 0;
    while (skip < replay.size() && (uchar(replay.at(skip)) & 0xC0) == 0x80) ++skip;
    QByteArray out;
    out.reserve(1 + replay.size() - skip);
    out.append('\x18');
    out.append(replay.constData() + skip, replay.size() - skip);
    return out;
}

class ReplayBuffer {
public:
    explicit ReplayBuffer(qsizetype capacity = kDefaultReplayCapacity)
        : m_capacity(std::max<qsizetype>(0, capacity)) {}

    qsizetype capacity() const { return m_capacity; }
    qsizetype size() const { return m_size; }
    bool isEmpty() const { return m_size == 0; }

    void clear() {
        m_buf.clear();
        m_head = 0;
        m_size = 0;
    }

    void append(const QByteArray& data) {
        if (m_capacity <= 0 || data.isEmpty()) return;
        const char* src = data.constData();
        qsizetype len = data.size();
        if (len >= m_capacity) {
            // Only the newest m_capacity bytes fit.
            m_buf = QByteArray(src + (len - m_capacity), m_capacity);
            m_head = 0;
            m_size = m_capacity;
            return;
        }
        if (m_buf.size() < m_capacity) {
            if (m_size + len <= m_capacity) {
                m_buf.append(src, len);
                m_size += len;
                return;
            }
            // Promote to full ring capacity.
            QByteArray linear = snapshot();
            m_buf.resize(m_capacity);
            memcpy(m_buf.data(), linear.constData(), size_t(linear.size()));
            m_head = 0;
            m_size = linear.size();
        }
        // Write into the ring at (m_head + m_size) % m_capacity.
        const qsizetype overflow = std::max<qsizetype>(0, (m_size + len) - m_capacity);
        if (overflow > 0) {
            m_head = (m_head + overflow) % m_capacity;
            m_size -= overflow;
        }
        qsizetype writePos = (m_head + m_size) % m_capacity;
        const qsizetype first = std::min(len, m_capacity - writePos);
        memcpy(m_buf.data() + writePos, src, size_t(first));
        if (len > first) memcpy(m_buf.data(), src + first, size_t(len - first));
        m_size += len;
    }

    QByteArray snapshot() const {
        if (m_size == 0) return {};
        if (m_buf.size() < m_capacity || m_head == 0) return m_buf.left(m_size);
        QByteArray out;
        out.resize(m_size);
        const qsizetype first = std::min(m_size, m_capacity - m_head);
        memcpy(out.data(), m_buf.constData() + m_head, size_t(first));
        if (m_size > first) memcpy(out.data() + first, m_buf.constData(), size_t(m_size - first));
        return out;
    }

    // The newest `len` bytes (all of them if it holds fewer), copying no more.
    QByteArray tail(qsizetype len) const {
        len = std::clamp<qsizetype>(len, 0, m_size);
        if (len == 0) return {};
        const qsizetype start = m_head + (m_size - len);
        if (m_buf.size() < m_capacity) return m_buf.mid(start, len);
        const qsizetype from = start % m_capacity;
        const qsizetype first = std::min(len, m_capacity - from);
        QByteArray out = m_buf.mid(from, first);
        if (len > first) out.append(m_buf.constData(), len - first);
        return out;
    }

private:
    QByteArray m_buf;
    qsizetype m_capacity = kDefaultReplayCapacity;
    qsizetype m_head = 0;
    qsizetype m_size = 0;
};

} // namespace cortlandd
