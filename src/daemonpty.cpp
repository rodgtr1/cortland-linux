#include "daemonpty.h"

#include "ptyprocess.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPair>
#include <QSet>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTimer>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

QString g_socketPathOverride;
QString g_controlSocketPathOverride;
bool g_autoStartEnabled = true;
QSet<QPair<QString, QString>> g_failedTakeovers;

pid_t peerPidForFd(int fd) {
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && len == sizeof(cred))
        return cred.pid;
    return -1;
}

int connectUnixSocket(const QString& path, int& outErrno) {
    outErrno = 0;
    const QByteArray encoded = QFile::encodeName(path);
    sockaddr_un addr{};
    if (encoded.size() >= qsizetype(sizeof(addr.sun_path))) {
        outErrno = ENAMETOOLONG;
        return -1;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        outErrno = errno;
        return -1;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        outErrno = errno;
        ::close(fd);
        return -1;
    }
    return fd;
}

void closeInheritedFdsForDaemon(bool keepStderr) {
    const unsigned first = keepStderr ? 3u : 0u;
    if (!keepStderr) {
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, 0);
            ::dup2(devnull, 1);
            ::dup2(devnull, 2);
            if (devnull > 2) ::close(devnull);
        }
    } else {
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, 0);
            ::dup2(devnull, 1);
            if (devnull > 2) ::close(devnull);
        }
    }
    const unsigned closeFrom = std::max(3u, first);
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, closeFrom, ~0u, 0u) == 0) return;
#endif
    long max = ::sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 65536) max = 65536;
    for (int fd = int(closeFrom); fd < max; ++fd) ::close(fd);
}

// Launches cortlandd fully detached via double-fork + setsid so it outlives
// the GUI window and never leaves a zombie in the GUI process. If
// `outGrandchildPid` is non-null, writes the detached daemon's PID to it.
bool spawnDetachedDaemon(const QString& binPath, const QString& sockPath, bool takeover = false,
                         pid_t* outGrandchildPid = nullptr) {
    if (outGrandchildPid) *outGrandchildPid = -1;
    const QByteArray bin = QFile::encodeName(binPath);
    const QByteArray sockArg = QByteArrayLiteral("--socket");
    const QByteArray sock = QFile::encodeName(sockPath);
    const QByteArray ctrlArg = QByteArrayLiteral("--control-socket");
    const QByteArray ctrl = QFile::encodeName(g_controlSocketPathOverride);
    const QByteArray cfgArg = QByteArrayLiteral("--config");
    const QByteArray cfg = QFile::encodeName(qEnvironmentVariable("CORTLAND_CONFIG_FILE"));
    const QByteArray takeoverArg = QByteArrayLiteral("--takeover");
    const bool keepStderr = qEnvironmentVariableIntValue("CORTLAND_DAEMON_LOG_STDERR") != 0;

    char* argv[10]{};
    int argc = 0;
    argv[argc++] = const_cast<char*>(bin.constData());
    argv[argc++] = const_cast<char*>(sockArg.constData());
    argv[argc++] = const_cast<char*>(sock.constData());
    if (!ctrl.isEmpty()) {
        argv[argc++] = const_cast<char*>(ctrlArg.constData());
        argv[argc++] = const_cast<char*>(ctrl.constData());
    }
    if (!cfg.isEmpty()) {
        argv[argc++] = const_cast<char*>(cfgArg.constData());
        argv[argc++] = const_cast<char*>(cfg.constData());
    }
    if (takeover) {
        argv[argc++] = const_cast<char*>(takeoverArg.constData());
    }
    argv[argc] = nullptr;

    int pidPipe[2] = {-1, -1};
    if (outGrandchildPid) {
        if (::pipe2(pidPipe, O_CLOEXEC) != 0) {
            pidPipe[0] = pidPipe[1] = -1;
        }
    }

    const pid_t mid = ::fork();
    if (mid < 0) {
        if (pidPipe[0] >= 0) ::close(pidPipe[0]);
        if (pidPipe[1] >= 0) ::close(pidPipe[1]);
        return false;
    }
    if (mid == 0) {
        if (pidPipe[0] >= 0) ::close(pidPipe[0]);
        ::setsid();
        const pid_t grand = ::fork();
        if (grand < 0) _exit(127);
        if (grand > 0) {
            if (pidPipe[1] >= 0) {
                [[maybe_unused]] const ssize_t ignored = ::write(pidPipe[1], &grand, sizeof(grand));
                ::close(pidPipe[1]);
            }
            _exit(0);
        }
        if (pidPipe[1] >= 0) ::close(pidPipe[1]);
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGCHLD, SIG_DFL);
        closeInheritedFdsForDaemon(keepStderr);
        ::execv(bin.constData(), argv);
        _exit(127);
    }
    if (pidPipe[1] >= 0) ::close(pidPipe[1]);
    if (pidPipe[0] >= 0) {
        pid_t grand = -1;
        ssize_t got = 0;
        while (got < ssize_t(sizeof(grand))) {
            const ssize_t n = ::read(pidPipe[0], reinterpret_cast<char*>(&grand) + got, sizeof(grand) - size_t(got));
            if (n > 0) got += n;
            else if (n < 0 && errno == EINTR) continue;
            else break;
        }
        ::close(pidPipe[0]);
        if (got == ssize_t(sizeof(grand)) && outGrandchildPid) *outGrandchildPid = grand;
    }
    int status = 0;
    while (::waitpid(mid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool writeAllSyncFd(int fd, const QByteArray& data, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    qsizetype sent = 0;
    while (sent < data.size()) {
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) return false;
        pollfd p{fd, POLLOUT, 0};
        const int prc = ::poll(&p, 1, remaining);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) return false;
        const ssize_t n = ::send(fd, data.constData() + sent, size_t(data.size() - sent), MSG_NOSIGNAL);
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

bool readFrameSyncFd(int fd, QByteArray& inbuf, cortlandd::Frame& out, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (true) {
        const cortlandd::DecodeResult r = cortlandd::decodeFrame(inbuf, out);
        if (r == cortlandd::DecodeResult::Ok) return true;
        if (r == cortlandd::DecodeResult::Invalid) return false;
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) return false;
        pollfd p{fd, POLLIN, 0};
        const int prc = ::poll(&p, 1, remaining);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) return false;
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

struct HandshakeInfo {
    bool ok = false;
    uint32_t serverVersion = 0;
    QString serverBuildId;
    bool legacyDaemon = false;
    bool versionMismatch = false;
    QString error;
};

HandshakeInfo performHandshake(int fd, QByteArray& inbuf, uint32_t clientVersion) {
    HandshakeInfo info;
    if (!writeAllSyncFd(fd, cortlandd::encodeHello(clientVersion), 500)) {
        info.error = QStringLiteral("failed to send Hello to cortlandd");
        return info;
    }
    cortlandd::Frame ack;
    if (!readFrameSyncFd(fd, inbuf, ack, 500) || ack.type != cortlandd::FrameType::HelloAck) {
        info.error = QStringLiteral("did not receive HelloAck from cortlandd");
        return info;
    }
    bool ackOk = false;
    QString err;
    if (!cortlandd::decodeHelloAck(ack.payload, info.serverVersion, ackOk, err, &info.serverBuildId)) {
        info.error = QStringLiteral("malformed HelloAck from cortlandd");
        return info;
    }
    if (!ackOk) {
        if (info.serverVersion == 1 && clientVersion >= 2) {
            info.legacyDaemon = true;
            info.error = err.isEmpty() ? QStringLiteral("legacy cortlandd v1 running") : err;
        } else {
            info.versionMismatch = true;
            info.error = err.isEmpty()
                             ? QStringLiteral("cortlandd protocol version mismatch: client v%1, daemon v%2")
                                   .arg(clientVersion)
                                   .arg(info.serverVersion)
                             : err;
        }
        return info;
    }
    if (info.serverVersion < cortlandd::kMinProtocolVersion) {
        info.versionMismatch = true;
        info.error = QStringLiteral("cortlandd protocol version unsupported: daemon v%1").arg(info.serverVersion);
        return info;
    }
    info.ok = true;
    return info;
}

int queryLegacyV1SessionCount(const QString& sock) {
    int err = 0;
    const int fd = connectUnixSocket(sock, err);
    if (fd < 0) return 0;
    QByteArray inbuf;
    const HandshakeInfo hs = performHandshake(fd, inbuf, 1);
    if (!hs.ok) {
        ::close(fd);
        return 0;
    }
    if (!writeAllSyncFd(fd, cortlandd::encodeFrame(cortlandd::FrameType::List), 2000)) {
        ::close(fd);
        return 0;
    }
    cortlandd::Frame reply;
    const bool ok = readFrameSyncFd(fd, inbuf, reply, 2000) && reply.type == cortlandd::FrameType::SessionList;
    ::close(fd);
    if (!ok) return 0;
    return int(QJsonDocument::fromJson(reply.payload).object().value(QStringLiteral("sessions")).toArray().size());
}

} // namespace

// --- static helpers ----------------------------------------------------------

QString DaemonPty::socketPath() {
    if (!g_socketPathOverride.isEmpty()) return g_socketPathOverride;
    return cortlandd::defaultSocketPath();
}

void DaemonPty::setSocketPathOverride(const QString& path) { g_socketPathOverride = path; }

QString DaemonPty::controlSocketPathOverride() { return g_controlSocketPathOverride; }

void DaemonPty::setControlSocketPathOverride(const QString& path) { g_controlSocketPathOverride = path; }

bool DaemonPty::ensureDaemonRunning(const QString& socketPathOverride, QString* error) {
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    int fd = connectUnixSocket(sock, err);
    if (fd >= 0) {
        ::close(fd);
        return true;
    }
    if (!g_autoStartEnabled) {
        if (error) *error = QStringLiteral("cortlandd auto-start disabled");
        return false;
    }
    const QString bin = daemonBinaryPath();
    if (bin.isEmpty()) {
        if (error) *error = QStringLiteral("cortlandd binary not found");
        return false;
    }
    if (!spawnDetachedDaemon(bin, sock, /*takeover=*/false)) {
        if (error) *error = QStringLiteral("failed to launch cortlandd (%1)").arg(bin);
        return false;
    }
    QElapsedTimer wait;
    wait.start();
    while (wait.elapsed() < 1000) {
        fd = connectUnixSocket(sock, err);
        if (fd >= 0) {
            ::close(fd);
            return true;
        }
        ::usleep(20000);
    }
    if (error) *error = QStringLiteral("timed out waiting for cortlandd on %1").arg(sock);
    return false;
}

bool DaemonPty::autoStartEnabled() { return g_autoStartEnabled; }

void DaemonPty::setAutoStartEnabled(bool on) { g_autoStartEnabled = on; }

QString DaemonPty::daemonBinaryPath() {
    const QString envBin = qEnvironmentVariable("CORTLAND_DAEMON_BIN");
    if (!envBin.isEmpty()) return QFileInfo(envBin).isExecutable() ? envBin : QString();
    const QString appDir = QCoreApplication::applicationDirPath();
    if (!appDir.isEmpty()) {
        const QString sibling = appDir + QStringLiteral("/cortlandd");
        if (QFileInfo(sibling).isExecutable()) return sibling;
        const QString devTool = appDir + QStringLiteral("/tools/cortlandd");
        if (QFileInfo(devTool).isExecutable()) return devTool;
    }
    return QStandardPaths::findExecutable(QStringLiteral("cortlandd"));
}

DaemonProbeResult DaemonPty::probeDaemon(const QString& socketPathOverride) {
    DaemonProbeResult res;
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    const int fd = connectUnixSocket(sock, err);
    if (fd < 0) {
        if (err != ENOENT && err != ECONNREFUSED) {
            res.error = QStringLiteral("cannot connect to cortlandd at %1: %2")
                            .arg(sock, QString::fromLocal8Bit(std::strerror(err)));
        }
        return res;
    }
    res.running = true;
    QByteArray inbuf;
    const HandshakeInfo hs = performHandshake(fd, inbuf, cortlandd::kProtocolVersion);
    ::close(fd);
    res.protocolVersion = hs.serverVersion;
    res.buildId = hs.serverBuildId;
    res.legacyV1 = hs.legacyDaemon;
    res.error = hs.error;
    if (hs.legacyDaemon) {
        res.legacySessionCount = queryLegacyV1SessionCount(sock);
        cortlandd::logMessage(QStringLiteral("cortland"),
                              QStringLiteral("detected legacy v1 cortlandd on %1 with %2 sessions")
                                  .arg(sock)
                                  .arg(res.legacySessionCount));
        return res;
    }
    if (hs.ok && hs.serverVersion >= 2 && !hs.serverBuildId.isEmpty() && hs.serverBuildId != cortlandd::buildId()) {
        res.buildMismatch = true;
    }
    return res;
}

void DaemonPty::resetTakeoverStateForTest() { g_failedTakeovers.clear(); }

bool DaemonPty::takeoverDaemon(const QString& socketPathOverride, QString* error) {
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    const QString wantBuild = cortlandd::buildId();
    const QPair<QString, QString> key{sock, wantBuild};
    if (g_failedTakeovers.contains(key)) {
        const QString msg = QStringLiteral("skipping cortlandd --takeover on %1 (previous attempt for build %2 did not match)")
                                .arg(sock, wantBuild);
        if (error) *error = msg;
        return false;
    }
    const QString bin = daemonBinaryPath();
    if (bin.isEmpty()) {
        const QString msg = QStringLiteral("cortlandd binary not found for takeover");
        cortlandd::logMessage(QStringLiteral("cortland"), msg);
        g_failedTakeovers.insert(key);
        if (error) *error = msg;
        return false;
    }

    pid_t oldPeerPid = -1;
    {
        int err = 0;
        const int oldFd = connectUnixSocket(sock, err);
        if (oldFd >= 0) {
            oldPeerPid = peerPidForFd(oldFd);
            ::close(oldFd);
        }
    }

    cortlandd::logMessage(QStringLiteral("cortland"),
                          QStringLiteral("starting cortlandd --takeover on %1 (target build %2)")
                              .arg(sock, wantBuild));
    pid_t grandPid = -1;
    if (!spawnDetachedDaemon(bin, sock, /*takeover=*/true, &grandPid)) {
        const QString msg = QStringLiteral("failed to launch cortlandd --takeover (%1)").arg(bin);
        cortlandd::logMessage(QStringLiteral("cortland"), msg);
        g_failedTakeovers.insert(key);
        if (error) *error = msg;
        return false;
    }

    auto probeOnce = [&](pid_t& peerPidOut, HandshakeInfo& hsOut) -> bool {
        peerPidOut = -1;
        hsOut = {};
        int err = 0;
        const int fd = connectUnixSocket(sock, err);
        if (fd < 0) return false;
        peerPidOut = peerPidForFd(fd);
        QByteArray inbuf;
        hsOut = performHandshake(fd, inbuf, cortlandd::kProtocolVersion);
        ::close(fd);
        return hsOut.ok && hsOut.serverVersion >= 2;
    };

    QElapsedTimer wait;
    wait.start();
    while (wait.elapsed() < 1500) {
        pid_t peerPid = -1;
        HandshakeInfo hs;
        if (probeOnce(peerPid, hs)) {
            if (hs.serverBuildId == wantBuild) {
                cortlandd::logMessage(QStringLiteral("cortland"),
                                      QStringLiteral("takeover verified on %1 (build %2)").arg(sock, wantBuild));
                return true;
            }
            if (oldPeerPid > 0 && peerPid > 0 && peerPid != oldPeerPid) {
                const QString msg =
                    QStringLiteral("takeover finished on %1 with mismatched build id (wanted %2, got %3)")
                        .arg(sock, wantBuild, hs.serverBuildId);
                cortlandd::logMessage(QStringLiteral("cortland"), msg);
                g_failedTakeovers.insert(key);
                if (error) *error = msg;
                return false;
            }
        }
        if (grandPid > 0 && ::kill(grandPid, 0) < 0 && errno == ESRCH) {
            // Spawned cortlandd --takeover exited (no-op or failure); check once more.
            if (probeOnce(peerPid, hs) && hs.serverBuildId == wantBuild) {
                cortlandd::logMessage(QStringLiteral("cortland"),
                                      QStringLiteral("takeover verified on %1 (build %2)").arg(sock, wantBuild));
                return true;
            }
            const QString msg =
                QStringLiteral("cortlandd --takeover exited on %1 without matching build id (wanted %2, got %3)")
                    .arg(sock, wantBuild, hs.serverBuildId.isEmpty() ? QStringLiteral("<none>") : hs.serverBuildId);
            cortlandd::logMessage(QStringLiteral("cortland"), msg);
            g_failedTakeovers.insert(key);
            if (error) *error = msg;
            return false;
        }
        ::usleep(20000);
    }
    const QString msg = QStringLiteral("timed out waiting for cortlandd takeover on %1").arg(sock);
    cortlandd::logMessage(QStringLiteral("cortland"), msg);
    g_failedTakeovers.insert(key);
    if (error) *error = msg;
    return false;
}

bool DaemonPty::killAllSessions(const QString& socketPathOverride, QString* error) {
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    const int fd = connectUnixSocket(sock, err);
    if (fd < 0) {
        // Daemon not running: nothing to kill.
        if (err == ENOENT || err == ECONNREFUSED) return true;
        if (error) *error = QStringLiteral("cannot connect to cortlandd: %1").arg(QString::fromLocal8Bit(std::strerror(err)));
        return false;
    }
    QByteArray inbuf;
    const HandshakeInfo hs = performHandshake(fd, inbuf, cortlandd::kProtocolVersion);
    if (!hs.ok) {
        ::close(fd);
        if (error) *error = hs.error;
        return false;
    }
    if (!writeAllSyncFd(fd, cortlandd::encodeFrame(cortlandd::FrameType::KillAll), 2000)) {
        ::close(fd);
        if (error) *error = QStringLiteral("failed to send KillAll");
        return false;
    }
    cortlandd::Frame reply;
    const bool ok = readFrameSyncFd(fd, inbuf, reply, 3000) && reply.type == cortlandd::FrameType::Ack;
    ::close(fd);
    if (!ok && error) *error = QStringLiteral("no Ack for KillAll");
    return ok;
}

bool DaemonPty::killSession(const QString& sessionId, const QString& socketPathOverride, QString* error) {
    if (sessionId.isEmpty()) return true;
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    const int fd = connectUnixSocket(sock, err);
    if (fd < 0) {
        if (err == ENOENT || err == ECONNREFUSED) return true;
        if (error) *error = QStringLiteral("cannot connect to cortlandd: %1").arg(QString::fromLocal8Bit(std::strerror(err)));
        return false;
    }
    QByteArray inbuf;
    const HandshakeInfo hs = performHandshake(fd, inbuf, cortlandd::kProtocolVersion);
    if (!hs.ok) {
        ::close(fd);
        if (error) *error = hs.error;
        return false;
    }
    if (!writeAllSyncFd(fd, cortlandd::encodeFrame(cortlandd::FrameType::Kill, sessionId.toUtf8()), 2000)) {
        ::close(fd);
        if (error) *error = QStringLiteral("failed to send Kill");
        return false;
    }
    cortlandd::Frame reply;
    const bool ok = readFrameSyncFd(fd, inbuf, reply, 3000) && reply.type == cortlandd::FrameType::Ack;
    ::close(fd);
    if (!ok && error) *error = QStringLiteral("no Ack for Kill");
    return ok;
}

bool DaemonPty::listSessions(QJsonArray& out, const QString& socketPathOverride, QString* error) {
    out = {};
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    const int fd = connectUnixSocket(sock, err);
    if (fd < 0) {
        if (error) *error = QStringLiteral("cannot connect to cortlandd: %1").arg(QString::fromLocal8Bit(std::strerror(err)));
        return false;
    }
    QByteArray inbuf;
    const HandshakeInfo hs = performHandshake(fd, inbuf, cortlandd::kProtocolVersion);
    if (!hs.ok) {
        ::close(fd);
        if (error) *error = hs.error;
        return false;
    }
    if (!writeAllSyncFd(fd, cortlandd::encodeFrame(cortlandd::FrameType::List), 2000)) {
        ::close(fd);
        if (error) *error = QStringLiteral("failed to send List");
        return false;
    }
    cortlandd::Frame reply;
    const bool ok = readFrameSyncFd(fd, inbuf, reply, 2000) && reply.type == cortlandd::FrameType::SessionList;
    ::close(fd);
    if (!ok) {
        if (error) *error = QStringLiteral("no SessionList reply");
        return false;
    }
    out = QJsonDocument::fromJson(reply.payload).object().value(QStringLiteral("sessions")).toArray();
    return true;
}

// --- DaemonPty ---------------------------------------------------------------

DaemonPty::DaemonPty(QObject* parent) : PtyBackend(parent) {}

DaemonPty::~DaemonPty() {
    // Detach only: destroying a DaemonPty on window quit leaves the session
    // alive in cortlandd. Explicit pane close calls closeSession() first.
    if (m_reconnectTimer) {
        m_reconnectTimer->stop();
        delete m_reconnectTimer;
        m_reconnectTimer = nullptr;
    }
    m_reconnecting = false;
    closeSocket();
}

bool DaemonPty::connectAndHandshake(bool allowAutoStart) {
    closeSocket();
    m_versionMismatch = false;
    m_legacyDaemon = false;
    m_lastError.clear();
    const QString sock = socketPath();
    int err = 0;
    int fd = connectUnixSocket(sock, err);
    if (fd < 0 && allowAutoStart && g_autoStartEnabled) {
        const QString bin = daemonBinaryPath();
        if (bin.isEmpty()) {
            m_lastError = QStringLiteral("cortlandd binary not found");
            return false;
        }
        if (!spawnDetachedDaemon(bin, sock)) {
            m_lastError = QStringLiteral("failed to launch cortlandd (%1)").arg(bin);
            return false;
        }
        QElapsedTimer wait;
        wait.start();
        while (wait.elapsed() < 1000) {
            fd = connectUnixSocket(sock, err);
            if (fd >= 0) break;
            ::usleep(15000);
        }
    }
    if (fd < 0) {
        m_lastError = QStringLiteral("cannot connect to cortlandd at %1: %2")
                          .arg(sock, QString::fromLocal8Bit(std::strerror(err)));
        return false;
    }
    m_fd = fd;
    m_inbuf.clear();
    HandshakeInfo hs = performHandshake(m_fd, m_inbuf, m_protocolVersion);
    if (!hs.ok) {
        m_legacyDaemon = hs.legacyDaemon;
        m_versionMismatch = hs.versionMismatch;
        m_lastError = hs.error;
        closeSocket();
        return false;
    }
    // If connected to a v2+ daemon with a different build id, trigger live
    // takeover once per process (when auto-start is enabled) and reconnect to
    // the new daemon. Never retry after a failed/mismatched takeover.
    const QString wantBuild = cortlandd::buildId();
    if (g_autoStartEnabled && hs.serverVersion >= 2 && !hs.serverBuildId.isEmpty() &&
        hs.serverBuildId != wantBuild && !g_failedTakeovers.contains({sock, wantBuild})) {
        closeSocket();
        QString takeErr;
        if (takeoverDaemon(sock, &takeErr)) {
            const int newFd = connectUnixSocket(sock, err);
            if (newFd >= 0) {
                m_fd = newFd;
                m_inbuf.clear();
                HandshakeInfo hs2 = performHandshake(m_fd, m_inbuf, m_protocolVersion);
                if (hs2.ok) return true;
                m_legacyDaemon = hs2.legacyDaemon;
                m_versionMismatch = hs2.versionMismatch;
                m_lastError = hs2.error;
                closeSocket();
                return false;
            }
        }
        // Takeover failed: reconnect to the old daemon if it is still serving.
        const int retryFd = connectUnixSocket(sock, err);
        if (retryFd < 0) {
            m_lastError = takeErr.isEmpty() ? QStringLiteral("daemon takeover failed") : takeErr;
            return false;
        }
        m_fd = retryFd;
        m_inbuf.clear();
        HandshakeInfo hsRetry = performHandshake(m_fd, m_inbuf, m_protocolVersion);
        if (!hsRetry.ok) {
            m_lastError = hsRetry.error;
            closeSocket();
            return false;
        }
    }
    return true;
}

bool DaemonPty::writeAllSync(const QByteArray& data, int timeoutMs) {
    return m_fd >= 0 && writeAllSyncFd(m_fd, data, timeoutMs);
}

bool DaemonPty::readFrameSync(cortlandd::Frame& out, int timeoutMs) {
    return m_fd >= 0 && readFrameSyncFd(m_fd, m_inbuf, out, timeoutMs);
}

bool DaemonPty::start(const QString& program, const QStringList& args, const QString& workingDirectory,
                      const QStringList& environment, int cols, int rows, int pixelWidth, int pixelHeight) {
    if (!connectAndHandshake(true)) return false;

    QJsonObject req;
    req[QStringLiteral("program")] = program;
    req[QStringLiteral("args")] = QJsonArray::fromStringList(args);
    req[QStringLiteral("cwd")] = workingDirectory;
    // Send the GUI's complete merged environment so children inherit the
    // current GUI session's PATH, SSH_AUTH_SOCK, WAYLAND_DISPLAY, DISPLAY, etc.,
    // not cortlandd's potentially stale startup environment.
    req[QStringLiteral("env")] = QJsonArray::fromStringList(Pty::buildEnvironment(environment));
    req[QStringLiteral("replaceEnv")] = true;
    req[QStringLiteral("cols")] = cols;
    req[QStringLiteral("rows")] = rows;
    req[QStringLiteral("pixelWidth")] = pixelWidth;
    req[QStringLiteral("pixelHeight")] = pixelHeight;
    req[QStringLiteral("scopedToSelf")] = m_scoped;
    if (!m_spawnMeta.isEmpty()) req[QStringLiteral("meta")] = m_spawnMeta;

    if (!writeAllSync(cortlandd::encodeJsonFrame(cortlandd::FrameType::Spawn, req), 500)) {
        m_lastError = QStringLiteral("failed to send Spawn to cortlandd");
        closeSocket();
        return false;
    }
    cortlandd::Frame reply;
    if (!readFrameSync(reply, 1000) || reply.type != cortlandd::FrameType::Spawned) {
        m_lastError = QStringLiteral("did not receive Spawned from cortlandd");
        closeSocket();
        return false;
    }
    const QJsonObject obj = QJsonDocument::fromJson(reply.payload).object();
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        m_lastError = obj.value(QStringLiteral("error")).toString(QStringLiteral("spawn failed"));
        closeSocket();
        return false;
    }
    m_sessionId = obj.value(QStringLiteral("sessionId")).toString();
    m_pid = pid_t(obj.value(QStringLiteral("pid")).toInteger(0));
    m_lastCols = cols;
    m_lastRows = rows;
    m_lastPixelWidth = pixelWidth;
    m_lastPixelHeight = pixelHeight;
    m_exited = false;
    startAsyncIO();
    return true;
}

bool DaemonPty::attach(const QString& sessionId, int cols, int rows, int pixelWidth, int pixelHeight) {
    if (sessionId.isEmpty()) return false;
    // Do not auto-start cortlandd for attach: if no daemon is running, the
    // session cannot exist, and caller will fall through to start().
    if (!connectAndHandshake(false)) return false;

    QJsonObject req;
    req[QStringLiteral("sessionId")] = sessionId;
    req[QStringLiteral("cols")] = cols;
    req[QStringLiteral("rows")] = rows;
    req[QStringLiteral("pixelWidth")] = pixelWidth;
    req[QStringLiteral("pixelHeight")] = pixelHeight;

    if (!writeAllSync(cortlandd::encodeJsonFrame(cortlandd::FrameType::Attach, req), 500)) {
        m_lastError = QStringLiteral("failed to send Attach to cortlandd");
        closeSocket();
        return false;
    }
    cortlandd::Frame reply;
    if (!readFrameSync(reply, 1000) || reply.type != cortlandd::FrameType::Attached) {
        m_lastError = QStringLiteral("did not receive Attached from cortlandd");
        closeSocket();
        return false;
    }
    const QJsonObject obj = QJsonDocument::fromJson(reply.payload).object();
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        m_lastError = obj.value(QStringLiteral("error")).toString(QStringLiteral("attach failed"));
        closeSocket();
        return false;
    }
    m_sessionId = obj.value(QStringLiteral("sessionId")).toString(sessionId);
    m_pid = pid_t(obj.value(QStringLiteral("pid")).toInteger(0));
    m_lastCols = cols;
    m_lastRows = rows;
    m_lastPixelWidth = pixelWidth;
    m_lastPixelHeight = pixelHeight;
    m_attachedExited = obj.value(QStringLiteral("exited")).toBool(false);
    m_attachedAgentState = obj.value(QStringLiteral("agentState")).toObject();
    m_exited = false;
    startAsyncIO();
    return true;
}

void DaemonPty::startAsyncIO() {
    ::fcntl(m_fd, F_SETFL, ::fcntl(m_fd, F_GETFL) | O_NONBLOCK);
    m_readNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_readNotifier, &QSocketNotifier::activated, this, &DaemonPty::onReadable);
    m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
    m_writeNotifier->setEnabled(false);
    connect(m_writeNotifier, &QSocketNotifier::activated, this, &DaemonPty::onWritable);
    if (!m_inbuf.isEmpty()) QTimer::singleShot(0, this, &DaemonPty::drainBufferedFrames);
}

void DaemonPty::drainBufferedFrames() {
    while (m_fd >= 0) {
        cortlandd::Frame frame;
        const cortlandd::DecodeResult r = cortlandd::decodeFrame(m_inbuf, frame);
        if (r == cortlandd::DecodeResult::NeedMore) break;
        if (r == cortlandd::DecodeResult::Invalid) {
            closeSocket();
            if (!m_exited && !m_closingSession) {
                m_exited = true;
                emit finished(-1);
            }
            return;
        }
        processFrame(frame);
    }
}

void DaemonPty::processFrame(const cortlandd::Frame& frame) {
    switch (frame.type) {
    case cortlandd::FrameType::Output:
        if (!frame.payload.isEmpty()) emit output(frame.payload);
        break;
    case cortlandd::FrameType::Exited: {
        int code = -1;
        cortlandd::decodeExited(frame.payload, code);
        if (!m_exited) {
            m_exited = true;
            closeSocket();
            emit finished(code);
        }
        break;
    }
    case cortlandd::FrameType::ReplayDone:
    case cortlandd::FrameType::Ack:
        break;
    default:
        break;
    }
}

void DaemonPty::onReadable() {
    char buf[65536];
    qsizetype total = 0;
    while (m_fd >= 0 && total < (1 << 20)) {
        const ssize_t n = ::recv(m_fd, buf, sizeof buf, 0);
        if (n > 0) {
            m_inbuf.append(buf, n);
            total += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        // Daemon closed connection (e.g. during live upgrade handoff). Drain
        // any buffered frames first; if the session did not exit, transparently
        // reconnect and re-attach with backoff before giving up.
        drainBufferedFrames();
        closeSocket();
        if (!m_exited && !m_closingSession) {
            if (!m_sessionId.isEmpty()) {
                beginReconnect();
            } else {
                m_exited = true;
                emit finished(-1);
            }
        }
        return;
    }
    drainBufferedFrames();
}

void DaemonPty::beginReconnect() {
    if (m_reconnecting || m_exited || m_closingSession) return;
    m_reconnecting = true;
    m_reconnectDeadline.start();
    m_reconnectBackoffMs = 20;
    if (!m_reconnectTimer) {
        m_reconnectTimer = new QTimer(this);
        m_reconnectTimer->setSingleShot(true);
        connect(m_reconnectTimer, &QTimer::timeout, this, &DaemonPty::attemptReconnect);
    }
    m_reconnectTimer->start(m_reconnectBackoffMs);
}

void DaemonPty::attemptReconnect() {
    if (!m_reconnecting || m_exited || m_closingSession) return;
    const QString sock = socketPath();
    int err = 0;
    const int fd = connectUnixSocket(sock, err);
    if (fd >= 0) {
        QByteArray inbuf;
        const HandshakeInfo hs = performHandshake(fd, inbuf, m_protocolVersion);
        if (hs.ok) {
            QJsonObject req;
            req[QStringLiteral("sessionId")] = m_sessionId;
            req[QStringLiteral("cols")] = m_lastCols;
            req[QStringLiteral("rows")] = m_lastRows;
            req[QStringLiteral("pixelWidth")] = m_lastPixelWidth;
            req[QStringLiteral("pixelHeight")] = m_lastPixelHeight;
            req[QStringLiteral("replay")] = false;
            if (writeAllSyncFd(fd, cortlandd::encodeJsonFrame(cortlandd::FrameType::Attach, req), 2000)) {
                cortlandd::Frame reply;
                if (readFrameSyncFd(fd, inbuf, reply, 3000) && reply.type == cortlandd::FrameType::Attached) {
                    const QJsonObject obj = QJsonDocument::fromJson(reply.payload).object();
                    if (obj.value(QStringLiteral("ok")).toBool(false)) {
                        m_fd = fd;
                        m_inbuf = std::move(inbuf);
                        m_pid = pid_t(obj.value(QStringLiteral("pid")).toInteger(m_pid));
                        m_reconnecting = false;
                        startAsyncIO();
                        if (!m_reconnectPendingInput.isEmpty()) {
                            const QByteArray queued = std::move(m_reconnectPendingInput);
                            m_reconnectPendingInput.clear();
                            sendAsync(cortlandd::encodeFrame(cortlandd::FrameType::Input, queued));
                        }
                        cortlandd::logMessage(QStringLiteral("daemonpty"),
                                              QStringLiteral("reconnected session %1 on %2").arg(m_sessionId, sock));
                        return;
                    }
                    // Explicit rejection (e.g. session not found): stop retrying.
                    const QString reason = obj.value(QStringLiteral("error")).toString(QStringLiteral("attach failed"));
                    ::close(fd);
                    m_reconnecting = false;
                    m_reconnectPendingInput.clear();
                    m_exited = true;
                    cortlandd::logMessage(QStringLiteral("daemonpty"),
                                          QStringLiteral("reconnect rejected for %1: %2").arg(m_sessionId, reason));
                    emit finished(-1);
                    return;
                }
            }
        }
        ::close(fd);
    }

    if (m_reconnectDeadline.elapsed() < kReconnectTimeoutMs) {
        m_reconnectBackoffMs = std::min(m_reconnectBackoffMs * 2, 500);
        m_reconnectTimer->start(m_reconnectBackoffMs);
        return;
    }

    m_reconnecting = false;
    m_reconnectPendingInput.clear();
    m_exited = true;
    cortlandd::logMessage(QStringLiteral("daemonpty"),
                          QStringLiteral("reconnect timed out for session %1 on %2").arg(m_sessionId, sock));
    emit finished(-1);
}

bool DaemonPty::sendAsync(const QByteArray& encoded) {
    if (m_fd < 0 || encoded.isEmpty()) return false;
    const qsizetype pending = m_outbox.size() - m_outboxOffset;
    if (pending == 0) {
        qsizetype sent = 0;
        while (sent < encoded.size()) {
            const ssize_t n = ::send(m_fd, encoded.constData() + sent, size_t(encoded.size() - sent), MSG_NOSIGNAL);
            if (n > 0) {
                sent += n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            // Peer closed connection (e.g. during daemon swap): trigger reconnect.
            closeSocket();
            if (!m_exited && !m_closingSession && !m_sessionId.isEmpty()) beginReconnect();
            return false;
        }
        if (sent == encoded.size()) return true;
        m_outbox.append(encoded.constData() + sent, encoded.size() - sent);
        if (m_writeNotifier) m_writeNotifier->setEnabled(true);
        return true;
    }
    if (pending + encoded.size() > kMaxPendingWrite) {
        qWarning("daemonpty: %lld bytes dropped, %lld already queued",
                 static_cast<long long>(encoded.size()), static_cast<long long>(pending));
        return true;
    }
    m_outbox.append(encoded);
    if (m_writeNotifier) m_writeNotifier->setEnabled(true);
    return true;
}

void DaemonPty::onWritable() { flushOutbox(); }

void DaemonPty::flushOutbox() {
    while (m_fd >= 0 && m_outboxOffset < m_outbox.size()) {
        const qsizetype left = m_outbox.size() - m_outboxOffset;
        const ssize_t n = ::send(m_fd, m_outbox.constData() + m_outboxOffset, size_t(left), MSG_NOSIGNAL);
        if (n > 0) {
            m_outboxOffset += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (m_outboxOffset > (1 << 20)) {
                m_outbox.remove(0, m_outboxOffset);
                m_outboxOffset = 0;
            }
            return;
        }
        break;
    }
    m_outbox.clear();
    m_outboxOffset = 0;
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
}

void DaemonPty::write(const QByteArray& data) { write(data.constData(), size_t(data.size())); }

void DaemonPty::write(const char* data, size_t len) {
    if (len == 0) return;
    if (m_reconnecting) {
        if (m_reconnectPendingInput.size() + qsizetype(len) <= kMaxPendingWrite)
            m_reconnectPendingInput.append(data, qsizetype(len));
        return;
    }
    if (m_fd < 0) return;
    if (!sendAsync(cortlandd::encodeFrame(cortlandd::FrameType::Input, data, qsizetype(len))) && m_reconnecting) {
        if (m_reconnectPendingInput.size() + qsizetype(len) <= kMaxPendingWrite)
            m_reconnectPendingInput.append(data, qsizetype(len));
    }
}

void DaemonPty::resize(int cols, int rows, int pixelWidth, int pixelHeight) {
    m_lastCols = cols;
    m_lastRows = rows;
    m_lastPixelWidth = pixelWidth;
    m_lastPixelHeight = pixelHeight;
    if (m_fd < 0) return;
    sendAsync(cortlandd::encodeResize(cols, rows, pixelWidth, pixelHeight));
}

void DaemonPty::closeSession() {
    m_closingSession = true;
    if (m_reconnectTimer) m_reconnectTimer->stop();
    const bool wasReconnecting = m_reconnecting;
    m_reconnecting = false;
    m_reconnectPendingInput.clear();
    if (m_fd >= 0) {
        const QByteArray killFrame = cortlandd::encodeFrame(cortlandd::FrameType::Kill);
        writeAllSync(killFrame, 500);
        cortlandd::Frame ack;
        // Wait briefly for Ack so the daemon finishes killing before we close.
        readFrameSync(ack, 500);
        closeSocket();
    } else if (wasReconnecting && !m_sessionId.isEmpty()) {
        killSession(m_sessionId);
    }
    m_exited = true;
}

void DaemonPty::closeSocket() {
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
    m_outbox.clear();
    m_outboxOffset = 0;
}

pid_t DaemonPty::foregroundPgrp() const { return ptyutil::foregroundPgrpForPid(m_pid); }

QString DaemonPty::foregroundWorkingDirectory() const {
    return ptyutil::workingDirectoryForPgrp(foregroundPgrp(), m_pid);
}

QString DaemonPty::foregroundProcessName() const {
    return ptyutil::processNameForPgrp(foregroundPgrp(), m_pid);
}
