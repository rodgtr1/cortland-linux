#include "daemonpty.h"

#include "portableruntime.h"
#include "ptyprocess.h"
#include "remotetransport.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QPair>
#include <QSet>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace {

QString g_socketPathOverride;
QString g_controlSocketPathOverride;
QString g_defaultWindowToken;
QMutex g_windowTokenMutex;
bool g_autoStartEnabled = true;
std::atomic<RemoteTransport*> g_remoteTransport{nullptr};
QMutex g_takeoverMutex;
QSet<QPair<QString, QString>> g_failedTakeovers;
std::atomic<int> g_ioTimeoutMs{5000};
std::atomic<int> g_replayTimeoutMs{3000};

bool isCancelled(const std::atomic<bool>* cancel) {
    return cancel && cancel->load(std::memory_order_relaxed);
}

struct OwnedFd {
    std::shared_ptr<int> fd;
    OwnedFd() = default;
    explicit OwnedFd(int raw)
        : fd(raw >= 0 ? std::shared_ptr<int>(new int(raw),
                                             [](int* p) {
                                                 if (*p >= 0) ::close(*p);
                                                 delete p;
                                             })
                      : nullptr) {}
    int get() const { return fd ? *fd : -1; }
    int release() {
        if (!fd) return -1;
        const int v = *fd;
        *fd = -1;
        return v;
    }
};

pid_t peerPidForFd(int fd) {
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && len == sizeof(cred))
        return cred.pid;
    return -1;
}

int connectUnixSocket(const QString& path, int& outErrno, int timeoutMs = 1000,
                      const std::atomic<bool>* cancel = nullptr) {
    outErrno = 0;
    if (isCancelled(cancel)) {
        outErrno = ECANCELED;
        return -1;
    }
    const QByteArray encoded = QFile::encodeName(path);
    sockaddr_un addr{};
    if (encoded.size() >= qsizetype(sizeof(addr.sun_path))) {
        outErrno = ENAMETOOLONG;
        return -1;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        outErrno = errno;
        return -1;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS && errno != EAGAIN) {
        outErrno = errno;
        ::close(fd);
        return -1;
    }
    if (rc < 0) {
        QElapsedTimer timer;
        timer.start();
        while (true) {
            if (isCancelled(cancel)) {
                outErrno = ECANCELED;
                ::close(fd);
                return -1;
            }
            const int remaining = timeoutMs - int(timer.elapsed());
            if (remaining <= 0) {
                outErrno = ETIMEDOUT;
                ::close(fd);
                return -1;
            }
            pollfd p{fd, POLLOUT, 0};
            const int slice = cancel ? std::min(remaining, 50) : remaining;
            const int prc = ::poll(&p, 1, slice);
            if (prc < 0) {
                if (errno == EINTR) continue;
                outErrno = errno;
                ::close(fd);
                return -1;
            }
            if (prc == 0) continue;
            int soErr = 0;
            socklen_t len = sizeof(soErr);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
                outErrno = soErr ? soErr : errno;
                ::close(fd);
                return -1;
            }
            break;
        }
    }
    if (!cortlandd::peerUidMatches(fd)) {
        // Someone else's socket at our path: never talk to it.
        outErrno = EPERM;
        ::close(fd);
        return -1;
    }
    return fd;
}

int connectDaemonFd(const QString& path, int& outErrno, int timeoutMs = 1000,
                    const std::atomic<bool>* cancel = nullptr, QString* remoteErr = nullptr) {
    if (RemoteTransport* rt = g_remoteTransport.load(std::memory_order_acquire)) {
        outErrno = 0;
        QString err;
        const int fd = rt->openChannel(timeoutMs, &err, cancel);
        if (fd < 0) {
            outErrno = ECONNREFUSED;
            if (remoteErr) *remoteErr = err;
        }
        return fd;
    }
    return connectUnixSocket(path, outErrno, timeoutMs, cancel);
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
bool spawnDetachedDaemon(const QString& binPath, const QString& sockPath, const QString& controlSockPath,
                         bool takeover = false, pid_t* outGrandchildPid = nullptr) {
    if (outGrandchildPid) *outGrandchildPid = -1;
    const QByteArray bin = QFile::encodeName(binPath);
    const QByteArray sockArg = QByteArrayLiteral("--socket");
    const QByteArray sock = QFile::encodeName(sockPath);
    const QByteArray ctrlArg = QByteArrayLiteral("--control-socket");
    const QByteArray ctrl = QFile::encodeName(controlSockPath);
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

bool writeAllSyncFd(int fd, const QByteArray& data, int timeoutMs, const std::atomic<bool>* cancel = nullptr) {
    QElapsedTimer timer;
    timer.start();
    qsizetype sent = 0;
    while (sent < data.size()) {
        if (isCancelled(cancel)) return false;
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) return false;
        pollfd p{fd, POLLOUT, 0};
        const int slice = cancel ? std::min(remaining, 50) : remaining;
        const int prc = ::poll(&p, 1, slice);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) continue;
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

bool readFrameSyncFd(int fd, QByteArray& inbuf, cortlandd::Frame& out, int timeoutMs,
                     const std::atomic<bool>* cancel = nullptr) {
    QElapsedTimer timer;
    timer.start();
    while (true) {
        if (isCancelled(cancel)) return false;
        const cortlandd::DecodeResult r = cortlandd::decodeFrame(inbuf, out);
        if (r == cortlandd::DecodeResult::Ok) return true;
        if (r == cortlandd::DecodeResult::Invalid) return false;
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) return false;
        pollfd p{fd, POLLIN, 0};
        const int slice = cancel ? std::min(remaining, 50) : remaining;
        const int prc = ::poll(&p, 1, slice);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (prc == 0) continue;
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

HandshakeInfo performHandshake(int fd, QByteArray& inbuf, uint32_t clientVersion, int timeoutMs = 500,
                               const std::atomic<bool>* cancel = nullptr) {
    HandshakeInfo info;
    if (!writeAllSyncFd(fd, cortlandd::encodeHello(clientVersion), std::min(timeoutMs, 2000), cancel)) {
        info.error = QStringLiteral("failed to send Hello to cortlandd");
        return info;
    }
    cortlandd::Frame ack;
    if (!readFrameSyncFd(fd, inbuf, ack, timeoutMs, cancel) || ack.type != cortlandd::FrameType::HelloAck) {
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

bool takeoverDaemonImpl(const QString& sock, const QString& ctrlSock, const QString& bin, const QString& wantBuild,
                        QString* error = nullptr, const std::atomic<bool>* cancel = nullptr) {
    const QPair<QString, QString> key{sock, wantBuild};
    {
        QMutexLocker lock(&g_takeoverMutex);
        if (g_failedTakeovers.contains(key)) {
            const QString msg =
                QStringLiteral("skipping cortlandd --takeover on %1 (previous attempt for build %2 did not match)")
                    .arg(sock, wantBuild);
            if (error) *error = msg;
            return false;
        }
    }
    auto recordFailure = [&] {
        QMutexLocker lock(&g_takeoverMutex);
        g_failedTakeovers.insert(key);
    };
    if (bin.isEmpty()) {
        const QString msg = QStringLiteral("cortlandd binary not found for takeover");
        cortlandd::logMessage(QStringLiteral("cortland"), msg);
        recordFailure();
        if (error) *error = msg;
        return false;
    }

    pid_t oldPeerPid = -1;
    {
        int err = 0;
        const int oldFd = connectUnixSocket(sock, err, 500, cancel);
        if (oldFd >= 0) {
            oldPeerPid = peerPidForFd(oldFd);
            ::close(oldFd);
        }
    }
    if (isCancelled(cancel)) return false;

    cortlandd::logMessage(QStringLiteral("cortland"),
                          QStringLiteral("starting cortlandd --takeover on %1 (target build %2)")
                              .arg(sock, wantBuild));
    pid_t grandPid = -1;
    if (!spawnDetachedDaemon(bin, sock, ctrlSock, /*takeover=*/true, &grandPid)) {
        const QString msg = QStringLiteral("failed to launch cortlandd --takeover (%1)").arg(bin);
        cortlandd::logMessage(QStringLiteral("cortland"), msg);
        recordFailure();
        if (error) *error = msg;
        return false;
    }

    auto probeOnce = [&](pid_t& peerPidOut, HandshakeInfo& hsOut) -> bool {
        peerPidOut = -1;
        hsOut = {};
        int err = 0;
        const int fd = connectUnixSocket(sock, err, 500, cancel);
        if (fd < 0) return false;
        peerPidOut = peerPidForFd(fd);
        QByteArray inbuf;
        hsOut = performHandshake(fd, inbuf, cortlandd::kProtocolVersion, 500, cancel);
        ::close(fd);
        return hsOut.ok && hsOut.serverVersion >= 2;
    };

    QElapsedTimer wait;
    wait.start();
    while (wait.elapsed() < 1500) {
        if (isCancelled(cancel)) return false;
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
                recordFailure();
                if (error) *error = msg;
                return false;
            }
        }
        if (grandPid > 0 && ::kill(grandPid, 0) < 0 && errno == ESRCH) {
            if (probeOnce(peerPid, hs) && hs.serverBuildId == wantBuild) {
                cortlandd::logMessage(QStringLiteral("cortland"),
                                      QStringLiteral("takeover verified on %1 (build %2)").arg(sock, wantBuild));
                return true;
            }
            const QString msg =
                QStringLiteral("cortlandd --takeover exited on %1 without matching build id (wanted %2, got %3)")
                    .arg(sock, wantBuild, hs.serverBuildId.isEmpty() ? QStringLiteral("<none>") : hs.serverBuildId);
            cortlandd::logMessage(QStringLiteral("cortland"), msg);
            recordFailure();
            if (error) *error = msg;
            return false;
        }
        ::usleep(20000);
    }
    const QString msg = QStringLiteral("timed out waiting for cortlandd takeover on %1").arg(sock);
    cortlandd::logMessage(QStringLiteral("cortland"), msg);
    recordFailure();
    if (error) *error = msg;
    return false;
}

struct ConnectResult {
    bool ok = false;
    OwnedFd fd;
    QByteArray inbuf;
    bool legacyDaemon = false;
    bool versionMismatch = false;
    QString error;
};

ConnectResult connectAndHandshakeWorker(const QString& sock, const QString& ctrlSock, const QString& bin,
                                        bool allowAutoStart, bool autoStartEnabled, const QString& wantBuild,
                                        uint32_t protocolVersion, int ioTimeoutMs,
                                        const std::atomic<bool>* cancel = nullptr) {
    ConnectResult res;
    const bool remote = g_remoteTransport.load(std::memory_order_acquire) != nullptr;
    int err = 0;
    QString remoteErr;
    int fd = connectDaemonFd(sock, err, std::min(ioTimeoutMs, 2000), cancel, &remoteErr);
    if (fd < 0 && err != EPERM && !remote && !isCancelled(cancel) && allowAutoStart && autoStartEnabled) {
        if (bin.isEmpty()) {
            res.error = QStringLiteral("cortlandd binary not found");
            return res;
        }
        if (!spawnDetachedDaemon(bin, sock, ctrlSock)) {
            res.error = QStringLiteral("failed to launch cortlandd (%1)").arg(bin);
            return res;
        }
        QElapsedTimer wait;
        wait.start();
        while (wait.elapsed() < 1000 && !isCancelled(cancel)) {
            fd = connectUnixSocket(sock, err, 500, cancel);
            if (fd >= 0) break;
            ::usleep(15000);
        }
    }
    if (fd < 0) {
        res.error = !remoteErr.isEmpty()
                        ? remoteErr
                        : QStringLiteral("cannot connect to cortlandd at %1: %2")
                              .arg(sock, QString::fromLocal8Bit(std::strerror(err)));
        return res;
    }
    OwnedFd owned(fd);
    QByteArray inbuf;
    HandshakeInfo hs = performHandshake(owned.get(), inbuf, protocolVersion, ioTimeoutMs, cancel);
    if (!hs.ok) {
        res.legacyDaemon = hs.legacyDaemon;
        res.versionMismatch = hs.versionMismatch;
        res.error = hs.error;
        return res;
    }
    if (remote) {
        res.ok = true;
        res.fd = std::move(owned);
        res.inbuf = std::move(inbuf);
        return res;
    }
    bool failedBefore = false;
    {
        QMutexLocker lock(&g_takeoverMutex);
        failedBefore = g_failedTakeovers.contains({sock, wantBuild});
    }
    if (autoStartEnabled && hs.serverVersion >= 2 && !hs.serverBuildId.isEmpty() &&
        hs.serverBuildId != wantBuild && !failedBefore) {
        owned = OwnedFd{};
        QString takeErr;
        if (takeoverDaemonImpl(sock, ctrlSock, bin, wantBuild, &takeErr, cancel)) {
            const int newFd = connectUnixSocket(sock, err, std::min(ioTimeoutMs, 2000), cancel);
            if (newFd >= 0) {
                OwnedFd owned2(newFd);
                QByteArray inbuf2;
                HandshakeInfo hs2 = performHandshake(owned2.get(), inbuf2, protocolVersion, ioTimeoutMs, cancel);
                if (hs2.ok) {
                    res.ok = true;
                    res.fd = std::move(owned2);
                    res.inbuf = std::move(inbuf2);
                    return res;
                }
                res.legacyDaemon = hs2.legacyDaemon;
                res.versionMismatch = hs2.versionMismatch;
                res.error = hs2.error;
                return res;
            }
        }
        if (isCancelled(cancel)) {
            res.error = QStringLiteral("cancelled");
            return res;
        }
        const int retryFd = connectUnixSocket(sock, err, std::min(ioTimeoutMs, 2000), cancel);
        if (retryFd < 0) {
            res.error = takeErr.isEmpty() ? QStringLiteral("daemon takeover failed") : takeErr;
            return res;
        }
        OwnedFd ownedRetry(retryFd);
        QByteArray inbufRetry;
        HandshakeInfo hsRetry = performHandshake(ownedRetry.get(), inbufRetry, protocolVersion, ioTimeoutMs, cancel);
        if (!hsRetry.ok) {
            res.error = hsRetry.error;
            return res;
        }
        res.ok = true;
        res.fd = std::move(ownedRetry);
        res.inbuf = std::move(inbufRetry);
        return res;
    }
    res.ok = true;
    res.fd = std::move(owned);
    res.inbuf = std::move(inbuf);
    return res;
}

struct AsyncOpResult {
    bool isStart = false;
    bool ok = false;
    OwnedFd fd;
    QByteArray inbuf;
    QString sock;
    QString sessionId;
    pid_t pid = -1;
    int initialCols = 80;
    int initialRows = 24;
    int initialPixelWidth = 0;
    int initialPixelHeight = 0;
    bool attachedExited = false;
    qint64 replayBytes = -1;
    QJsonObject attachedAgentState;
    bool legacyDaemon = false;
    bool versionMismatch = false;
    bool displaced = false;
    QString error;
};

struct ReconnectResult {
    bool ok = false;
    bool explicitReject = false;
    bool displaced = false;
    OwnedFd fd;
    QByteArray inbuf;
    pid_t pid = -1;
    int initialCols = 80;
    int initialRows = 24;
    int initialPixelWidth = 0;
    int initialPixelHeight = 0;
    qint64 replayBytes = -1;
    QString sock;
    QString reason;
};

// The Attached reply's replayBytes, or -1 when the daemon didn't send it.
qint64 attachedReplayBytes(const QJsonObject& attached) {
    const QJsonValue v = attached.value(QStringLiteral("replayBytes"));
    return v.isDouble() ? std::max<qint64>(0, v.toInteger()) : -1;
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

RemoteTransport* DaemonPty::remoteTransport() { return g_remoteTransport.load(std::memory_order_acquire); }

void DaemonPty::setRemoteTransport(RemoteTransport* transport) {
    g_remoteTransport.store(transport, std::memory_order_release);
}

bool DaemonPty::isRemoteMode() { return g_remoteTransport.load(std::memory_order_acquire) != nullptr; }

bool DaemonPty::ensureDaemonRunningCancellable(const QString& socketPathOverride,
                                               const QString& controlSocketOverride,
                                               const QString& daemonBinOverride,
                                               bool allowAutoStart,
                                               QString* error,
                                               const std::atomic<bool>* cancel) {
    if (RemoteTransport* rt = g_remoteTransport.load(std::memory_order_acquire)) {
        if (!rt->isConnected()) {
            if (error) *error = rt->lastError().isEmpty() ? QStringLiteral("remote transport not connected") : rt->lastError();
            return false;
        }
        QString rErr;
        const int fd = rt->openChannel(2000, &rErr, cancel);
        if (fd < 0) {
            if (error) *error = rErr;
            return false;
        }
        ::close(fd);
        return true;
    }
    const QString sock = socketPathOverride.isEmpty() ? cortlandd::defaultSocketPath() : socketPathOverride;
    int err = 0;
    int fd = connectUnixSocket(sock, err, 500, cancel);
    if (fd >= 0) {
        ::close(fd);
        return true;
    }
    if (isCancelled(cancel)) {
        if (error) *error = QStringLiteral("cancelled");
        return false;
    }
    if (!allowAutoStart) {
        if (error) *error = QStringLiteral("cortlandd auto-start disabled");
        return false;
    }
    if (daemonBinOverride.isEmpty()) {
        if (error) *error = QStringLiteral("cortlandd binary not found");
        return false;
    }
    if (!spawnDetachedDaemon(daemonBinOverride, sock, controlSocketOverride, /*takeover=*/false)) {
        if (error) *error = QStringLiteral("failed to launch cortlandd (%1)").arg(daemonBinOverride);
        return false;
    }
    QElapsedTimer wait;
    wait.start();
    while (wait.elapsed() < 1000) {
        if (isCancelled(cancel)) {
            if (error) *error = QStringLiteral("cancelled");
            return false;
        }
        fd = connectUnixSocket(sock, err, 500, cancel);
        if (fd >= 0) {
            ::close(fd);
            return true;
        }
        ::usleep(20000);
    }
    if (error) *error = QStringLiteral("timed out waiting for cortlandd on %1").arg(sock);
    return false;
}

bool DaemonPty::ensureDaemonRunning(const QString& socketPathOverride, QString* error) {
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    return ensureDaemonRunningCancellable(sock, g_controlSocketPathOverride, daemonBinaryPath(), g_autoStartEnabled,
                                          error, nullptr);
}

bool DaemonPty::autoStartEnabled() { return g_autoStartEnabled; }

void DaemonPty::setAutoStartEnabled(bool on) { g_autoStartEnabled = on; }

void DaemonPty::setIoTimeoutMsForTest(int ms) {
    g_ioTimeoutMs.store(ms > 0 ? ms : 5000, std::memory_order_relaxed);
}

int DaemonPty::ioTimeoutMs() { return g_ioTimeoutMs.load(std::memory_order_relaxed); }

void DaemonPty::setReplayTimeoutMsForTest(int ms) {
    g_replayTimeoutMs.store(ms > 0 ? ms : kDefaultReplayTimeoutMs, std::memory_order_relaxed);
}

int DaemonPty::replayTimeoutMs() { return g_replayTimeoutMs.load(std::memory_order_relaxed); }

QString DaemonPty::daemonBinaryPath() {
    const QString envBin = qEnvironmentVariable("CORTLAND_DAEMON_BIN");
    if (!envBin.isEmpty()) return QFileInfo(envBin).isExecutable() ? envBin : QString();
    // From the AppImage (or its extracted tree): the daemon outlives the
    // window, so it runs from the stable copy, never the bundle.
    if (portableruntime::active()) {
        const QString dir = portableruntime::runtimeDirectory();
        if (!dir.isEmpty()) return dir + QStringLiteral("/cortlandd");
    }
    const QString appDir = QCoreApplication::applicationDirPath();
    if (!appDir.isEmpty()) {
        const QString sibling = appDir + QStringLiteral("/cortlandd");
        if (QFileInfo(sibling).isExecutable()) return sibling;
        const QString devTool = appDir + QStringLiteral("/tools/cortlandd");
        if (QFileInfo(devTool).isExecutable()) return devTool;
    }
    return QStandardPaths::findExecutable(QStringLiteral("cortlandd"));
}

DaemonProbeResult DaemonPty::probeDaemon(const QString& socketPathOverride, bool quiet) {
    DaemonProbeResult res;
    const bool remote = isRemoteMode();
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    QString remoteErr;
    const int fd = connectDaemonFd(sock, err, remote ? 5000 : 1000, nullptr, &remoteErr);
    if (fd < 0) {
        if (!remoteErr.isEmpty()) {
            res.error = remoteErr;
        } else if (err != ENOENT && err != ECONNREFUSED) {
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
        if (quiet) return res;
        if (!remote) res.legacySessionCount = queryLegacyV1SessionCount(sock);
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

void DaemonPty::resetTakeoverStateForTest() {
    QMutexLocker lock(&g_takeoverMutex);
    g_failedTakeovers.clear();
}

bool DaemonPty::takeoverDaemon(const QString& socketPathOverride, QString* error) {
    if (isRemoteMode()) {
        if (error) *error = QStringLiteral("cannot run --takeover on a remote daemon");
        return false;
    }
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    return takeoverDaemonImpl(sock, g_controlSocketPathOverride, daemonBinaryPath(), cortlandd::buildId(), error,
                              nullptr);
}

DaemonPty::KillAllResult DaemonPty::endAllSessions(const QString& socketPathOverride, QString* error,
                                                   bool* notRunning) {
    if (notRunning) *notRunning = false;
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    QString remoteErr;
    const int fd = connectDaemonFd(sock, err, 2000, nullptr, &remoteErr);
    if (fd < 0) {
        if (notRunning) *notRunning = !isRemoteMode() && (err == ENOENT || err == ECONNREFUSED);
        if (error)
            *error = !remoteErr.isEmpty()
                         ? remoteErr
                         : QStringLiteral("cannot connect to cortlandd: %1").arg(QString::fromLocal8Bit(std::strerror(err)));
        return KillAllResult::Unreachable;
    }
    QByteArray inbuf;
    const HandshakeInfo hs = performHandshake(fd, inbuf, cortlandd::kProtocolVersion);
    if (!hs.ok) {
        ::close(fd);
        if (error) *error = hs.error;
        return KillAllResult::Unreachable;
    }
    if (!writeAllSyncFd(fd, cortlandd::encodeFrame(cortlandd::FrameType::KillAll), 2000)) {
        ::close(fd);
        if (error) *error = QStringLiteral("failed to send KillAll");
        return KillAllResult::Unconfirmed;
    }
    cortlandd::Frame reply;
    const bool ok = readFrameSyncFd(fd, inbuf, reply, 3000) && reply.type == cortlandd::FrameType::Ack;
    ::close(fd);
    if (!ok && error) *error = QStringLiteral("no Ack for KillAll");
    return ok ? KillAllResult::Ended : KillAllResult::Unconfirmed;
}

bool DaemonPty::killAllSessions(const QString& socketPathOverride, QString* error) {
    bool notRunning = false;
    QString why;
    if (endAllSessions(socketPathOverride, &why, &notRunning) == KillAllResult::Ended) return true;
    if (notRunning) return true;  // nothing to kill
    if (error) *error = why;
    return false;
}

bool DaemonPty::killSession(const QString& sessionId, const QString& socketPathOverride, QString* error) {
    if (sessionId.isEmpty()) return true;
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    QString remoteErr;
    const int fd = connectDaemonFd(sock, err, 2000, nullptr, &remoteErr);
    if (fd < 0) {
        if (!isRemoteMode() && (err == ENOENT || err == ECONNREFUSED)) return true;
        if (error)
            *error = !remoteErr.isEmpty()
                         ? remoteErr
                         : QStringLiteral("cannot connect to cortlandd: %1").arg(QString::fromLocal8Bit(std::strerror(err)));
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

bool DaemonPty::listSessions(QJsonArray& out, const QString& socketPathOverride, QString* error,
                             QJsonArray* tabLayouts) {
    out = {};
    if (tabLayouts) *tabLayouts = {};
    const QString sock = socketPathOverride.isEmpty() ? socketPath() : socketPathOverride;
    int err = 0;
    QString remoteErr;
    const int fd = connectDaemonFd(sock, err, 2000, nullptr, &remoteErr);
    if (fd < 0) {
        if (error)
            *error = !remoteErr.isEmpty()
                         ? remoteErr
                         : QStringLiteral("cannot connect to cortlandd: %1").arg(QString::fromLocal8Bit(std::strerror(err)));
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
    const QJsonObject list = QJsonDocument::fromJson(reply.payload).object();
    out = list.value(QStringLiteral("sessions")).toArray();
    if (tabLayouts) *tabLayouts = list.value(QStringLiteral("tabLayouts")).toArray();
    return true;
}

// --- DaemonPty ---------------------------------------------------------------

DaemonPty::DaemonPty(QObject* parent) : PtyBackend(parent) {}

DaemonPty::~DaemonPty() {
    // Detach only: destroying a DaemonPty on window quit leaves the session
    // alive in cortlandd. Explicit pane close calls closeSession() first.
    ++m_asyncGen;
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    if (m_reconnectTimer) {
        m_reconnectTimer->stop();
        delete m_reconnectTimer;
        m_reconnectTimer = nullptr;
    }
    if (m_replayTimer) {
        m_replayTimer->stop();
        delete m_replayTimer;
        m_replayTimer = nullptr;
    }
    m_connecting = false;
    m_reconnecting = false;
    m_reconnectInFlight = false;
    m_replaying = false;
    closeSocket();
}

bool DaemonPty::connectAndHandshake(bool allowAutoStart) {
    closeSocket();
    m_versionMismatch = false;
    m_legacyDaemon = false;
    m_lastError.clear();
    const QString sock = socketPath();
    ConnectResult cr = connectAndHandshakeWorker(sock, g_controlSocketPathOverride, daemonBinaryPath(), allowAutoStart,
                                                 g_autoStartEnabled, cortlandd::buildId(), m_protocolVersion,
                                                 ioTimeoutMs(), nullptr);
    if (!cr.ok) {
        m_legacyDaemon = cr.legacyDaemon;
        m_versionMismatch = cr.versionMismatch;
        m_lastError = cr.error;
        return false;
    }
    m_fd = cr.fd.release();
    m_inbuf = std::move(cr.inbuf);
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
    if (m_serverPrepare || isRemoteMode()) {
        req[QStringLiteral("serverPrepare")] = true;
        if (!program.isEmpty()) {
            QStringList argv{program};
            argv += args;
            req[QStringLiteral("argv")] = QJsonArray::fromStringList(argv);
        }
        if (!workingDirectory.isEmpty()) req[QStringLiteral("cwd")] = workingDirectory;
        if (!environment.isEmpty()) req[QStringLiteral("env")] = QJsonArray::fromStringList(environment);
        for (auto it = m_serverSpawnOpts.constBegin(); it != m_serverSpawnOpts.constEnd(); ++it)
            req[it.key()] = it.value();
    } else {
        req[QStringLiteral("program")] = program;
        req[QStringLiteral("args")] = QJsonArray::fromStringList(args);
        req[QStringLiteral("cwd")] = workingDirectory;
        // Send the GUI's complete merged environment so children inherit the
        // current GUI session's PATH, SSH_AUTH_SOCK, WAYLAND_DISPLAY, DISPLAY, etc.,
        // not cortlandd's potentially stale startup environment.
        req[QStringLiteral("env")] = QJsonArray::fromStringList(Pty::buildEnvironment(environment));
        req[QStringLiteral("replaceEnv")] = true;
        req[QStringLiteral("scopedToSelf")] = m_scoped;
    }
    req[QStringLiteral("cols")] = cols;
    req[QStringLiteral("rows")] = rows;
    req[QStringLiteral("pixelWidth")] = pixelWidth;
    req[QStringLiteral("pixelHeight")] = pixelHeight;
    if (!m_spawnMeta.isEmpty()) req[QStringLiteral("meta")] = m_spawnMeta;
    const QString winTok = !m_windowToken.isEmpty() ? m_windowToken : defaultWindowToken();
    if (!winTok.isEmpty()) req[QStringLiteral("windowToken")] = winTok;

    if (!writeAllSync(cortlandd::encodeJsonFrame(cortlandd::FrameType::Spawn, req), std::min(ioTimeoutMs(), 2000))) {
        m_lastError = QStringLiteral("failed to send Spawn to cortlandd");
        closeSocket();
        return false;
    }
    cortlandd::Frame reply;
    if (!readFrameSync(reply, ioTimeoutMs()) || reply.type != cortlandd::FrameType::Spawned) {
        m_lastError = QStringLiteral("did not receive Spawned from cortlandd");
        closeSocket();
        return false;
    }
    const QJsonObject obj = QJsonDocument::fromJson(reply.payload).object();
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        m_lastError = obj.value(QStringLiteral("error")).toString(QStringLiteral("spawn failed"));
        if (obj.value(QStringLiteral("displaced")).toBool(false)) {
            pauseForDisplacement();
        } else {
            closeSocket();
        }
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
    const QString winTok = !m_windowToken.isEmpty() ? m_windowToken : defaultWindowToken();
    if (!winTok.isEmpty()) req[QStringLiteral("windowToken")] = winTok;
    if (m_keepHeadless) req[QStringLiteral("keepHeadless")] = true;

    if (!writeAllSync(cortlandd::encodeJsonFrame(cortlandd::FrameType::Attach, req), std::min(ioTimeoutMs(), 2000))) {
        m_lastError = QStringLiteral("failed to send Attach to cortlandd");
        closeSocket();
        return false;
    }
    cortlandd::Frame reply;
    if (!readFrameSync(reply, ioTimeoutMs()) || reply.type != cortlandd::FrameType::Attached) {
        m_lastError = QStringLiteral("did not receive Attached from cortlandd");
        closeSocket();
        return false;
    }
    const QJsonObject obj = QJsonDocument::fromJson(reply.payload).object();
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        m_lastError = obj.value(QStringLiteral("error")).toString(QStringLiteral("attach failed"));
        if (obj.value(QStringLiteral("displaced")).toBool(false)) {
            m_sessionId = sessionId;
            pauseForDisplacement();
        } else {
            closeSocket();
        }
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
    beginReplay(attachedReplayBytes(obj));
    startAsyncIO();
    return true;
}

QByteArray DaemonPty::takePendingInput() {
    QByteArray out = std::move(m_reconnectPendingInput);
    m_reconnectPendingInput.clear();
    return out;
}

void DaemonPty::startAsync(const QString& program, const QStringList& args, const QString& workingDirectory,
                           const QStringList& environment, int cols, int rows, int pixelWidth, int pixelHeight) {
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    const uint64_t gen = ++m_asyncGen;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_cancelFlag = cancel;
    auto closeRequested = std::make_shared<std::atomic<bool>>(false);
    m_closeFlag = closeRequested;
    m_attachingSessionId.clear();

    closeSocket();
    m_versionMismatch = false;
    m_legacyDaemon = false;
    m_attachedExited = false;
    m_attachedAgentState = {};
    m_lastError.clear();
    m_exited = false;
    m_closingSession = false;
    m_connecting = true;
    m_lastCols = cols;
    m_lastRows = rows;
    m_lastPixelWidth = pixelWidth;
    m_lastPixelHeight = pixelHeight;
    m_lastSpawn = {program, args, workingDirectory, environment};
    m_respawnOnResume = false;

    const QString sock = socketPath();
    const QString ctrlSock = g_controlSocketPathOverride;
    const QString bin = daemonBinaryPath();
    const bool autoStart = g_autoStartEnabled;
    const QString wantBuild = cortlandd::buildId();
    const uint32_t protoVer = m_protocolVersion;
    const int timeoutMs = ioTimeoutMs();

    QJsonObject req;
    if (m_serverPrepare || isRemoteMode()) {
        req[QStringLiteral("serverPrepare")] = true;
        if (!program.isEmpty()) {
            QStringList argv{program};
            argv += args;
            req[QStringLiteral("argv")] = QJsonArray::fromStringList(argv);
        }
        if (!workingDirectory.isEmpty()) req[QStringLiteral("cwd")] = workingDirectory;
        if (!environment.isEmpty()) req[QStringLiteral("env")] = QJsonArray::fromStringList(environment);
        for (auto it = m_serverSpawnOpts.constBegin(); it != m_serverSpawnOpts.constEnd(); ++it)
            req[it.key()] = it.value();
    } else {
        req[QStringLiteral("program")] = program;
        req[QStringLiteral("args")] = QJsonArray::fromStringList(args);
        req[QStringLiteral("cwd")] = workingDirectory;
        req[QStringLiteral("env")] = QJsonArray::fromStringList(Pty::buildEnvironment(environment));
        req[QStringLiteral("replaceEnv")] = true;
        req[QStringLiteral("scopedToSelf")] = m_scoped;
    }
    req[QStringLiteral("cols")] = cols;
    req[QStringLiteral("rows")] = rows;
    req[QStringLiteral("pixelWidth")] = pixelWidth;
    req[QStringLiteral("pixelHeight")] = pixelHeight;
    if (!m_spawnMeta.isEmpty()) req[QStringLiteral("meta")] = m_spawnMeta;
    const QString winTok = !m_windowToken.isEmpty() ? m_windowToken : defaultWindowToken();
    if (!winTok.isEmpty()) req[QStringLiteral("windowToken")] = winTok;
    const QByteArray spawnFrame = cortlandd::encodeJsonFrame(cortlandd::FrameType::Spawn, req);

    m_spawnGen = gen;
    auto* watcher = new QFutureWatcher<AsyncOpResult>(this);
    connect(watcher, &QFutureWatcher<AsyncOpResult>::finished, this, [this, watcher, gen] {
        watcher->deleteLater();
        AsyncOpResult res = watcher->result();
        if (m_closingSession) {
            if (res.ok && !res.sessionId.isEmpty()) {
                const QString sid = res.sessionId;
                const QString sock = res.sock;
                (void)QtConcurrent::run([sid, sock] { DaemonPty::killSession(sid, sock); });
            }
            return;
        }
        if (gen != m_asyncGen) {
            if (m_paused && gen == m_pausedSpawnGen && !res.ok && res.displaced) m_respawnOnResume = true;
            return;
        }
        m_connecting = false;
        if (!res.ok) {
            if (res.displaced) {
                m_lastError = res.error;
                pauseForDisplacement();
                m_respawnOnResume = true;
                return;
            }
            m_legacyDaemon = res.legacyDaemon;
            m_versionMismatch = res.versionMismatch;
            m_lastError = res.error;
            emit startFailed(m_lastError);
            return;
        }
        m_fd = res.fd.release();
        m_inbuf = std::move(res.inbuf);
        m_sessionId = res.sessionId;
        m_pid = res.pid;
        m_exited = false;
        startAsyncIO();
        if (m_lastCols != res.initialCols || m_lastRows != res.initialRows ||
            m_lastPixelWidth != res.initialPixelWidth || m_lastPixelHeight != res.initialPixelHeight) {
            sendAsync(cortlandd::encodeResize(m_lastCols, m_lastRows, m_lastPixelWidth, m_lastPixelHeight));
        }
        if (!m_reconnectPendingInput.isEmpty()) {
            const QByteArray queued = std::move(m_reconnectPendingInput);
            m_reconnectPendingInput.clear();
            sendAsync(cortlandd::encodeFrame(cortlandd::FrameType::Input, queued));
        }
        emit started();
    });
    watcher->setFuture(QtConcurrent::run([sock, ctrlSock, bin, autoStart, wantBuild, protoVer, timeoutMs, spawnFrame,
                                          cols, rows, pixelWidth, pixelHeight, cancel,
                                          closeRequested]() -> AsyncOpResult {
        AsyncOpResult out;
        out.isStart = true;
        out.sock = sock;
        out.initialCols = cols;
        out.initialRows = rows;
        out.initialPixelWidth = pixelWidth;
        out.initialPixelHeight = pixelHeight;

        ConnectResult cr = connectAndHandshakeWorker(sock, ctrlSock, bin, /*allowAutoStart=*/true, autoStart, wantBuild,
                                                     protoVer, timeoutMs, cancel.get());
        if (!cr.ok) {
            out.legacyDaemon = cr.legacyDaemon;
            out.versionMismatch = cr.versionMismatch;
            out.error = cr.error;
            return out;
        }
        if (!writeAllSyncFd(cr.fd.get(), spawnFrame, std::min(timeoutMs, 2000), cancel.get())) {
            out.error = QStringLiteral("failed to send Spawn to cortlandd");
            return out;
        }
        // Spawn is on the wire, so the daemon may already be starting the
        // session: read the reply even if the pane is closed meanwhile (not
        // cancellable), so a close still finds the session and kills it.
        cortlandd::Frame reply;
        if (!readFrameSyncFd(cr.fd.get(), cr.inbuf, reply, timeoutMs) ||
            reply.type != cortlandd::FrameType::Spawned) {
            out.error = QStringLiteral("did not receive Spawned from cortlandd");
            return out;
        }
        const QJsonObject obj = QJsonDocument::fromJson(reply.payload).object();
        if (!obj.value(QStringLiteral("ok")).toBool(false)) {
            out.displaced = obj.value(QStringLiteral("displaced")).toBool(false);
            out.error = obj.value(QStringLiteral("error")).toString(QStringLiteral("spawn failed"));
            return out;
        }
        if (closeRequested->load(std::memory_order_relaxed)) {
            // The pane was closed while connecting: kill the new session on
            // this same connection, as closeSession() would have.
            const QByteArray killFrame = cortlandd::encodeFrame(cortlandd::FrameType::Kill);
            if (writeAllSyncFd(cr.fd.get(), killFrame, 500)) {
                cortlandd::Frame ack;
                readFrameSyncFd(cr.fd.get(), cr.inbuf, ack, 500);
            }
            out.error = QStringLiteral("closed while connecting");
            return out;
        }
        out.ok = true;
        out.fd = std::move(cr.fd);
        out.inbuf = std::move(cr.inbuf);
        out.sessionId = obj.value(QStringLiteral("sessionId")).toString();
        out.pid = pid_t(obj.value(QStringLiteral("pid")).toInteger(0));
        return out;
    }));
}

void DaemonPty::attachAsync(const QString& sessionId, int cols, int rows, int pixelWidth, int pixelHeight) {
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    const uint64_t gen = ++m_asyncGen;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_cancelFlag = cancel;

    closeSocket();
    m_versionMismatch = false;
    m_legacyDaemon = false;
    m_attachedExited = false;
    m_attachedAgentState = {};
    m_lastError.clear();
    m_exited = false;
    m_closingSession = false;
    m_lastCols = cols;
    m_lastRows = rows;
    m_lastPixelWidth = pixelWidth;
    m_lastPixelHeight = pixelHeight;

    if (sessionId.isEmpty()) {
        m_lastError = QStringLiteral("empty session id");
        QTimer::singleShot(0, this, [this, gen] {
            if (gen == m_asyncGen && !m_closingSession) emit attachFailed(m_lastError);
        });
        return;
    }

    m_connecting = true;
    m_replaying = true;
    m_attachingSessionId = sessionId;
    const QString sock = socketPath();
    const QString ctrlSock = g_controlSocketPathOverride;
    const QString bin = daemonBinaryPath();
    const bool autoStart = g_autoStartEnabled;
    const QString wantBuild = cortlandd::buildId();
    const uint32_t protoVer = m_protocolVersion;
    const int timeoutMs = ioTimeoutMs();

    QJsonObject req;
    req[QStringLiteral("sessionId")] = sessionId;
    req[QStringLiteral("cols")] = cols;
    req[QStringLiteral("rows")] = rows;
    req[QStringLiteral("pixelWidth")] = pixelWidth;
    req[QStringLiteral("pixelHeight")] = pixelHeight;
    const QString winTok = !m_windowToken.isEmpty() ? m_windowToken : defaultWindowToken();
    if (!winTok.isEmpty()) req[QStringLiteral("windowToken")] = winTok;
    if (m_keepHeadless) req[QStringLiteral("keepHeadless")] = true;
    const QByteArray attachFrame = cortlandd::encodeJsonFrame(cortlandd::FrameType::Attach, req);

    auto* watcher = new QFutureWatcher<AsyncOpResult>(this);
    connect(watcher, &QFutureWatcher<AsyncOpResult>::finished, this, [this, watcher, gen, sessionId] {
        watcher->deleteLater();
        AsyncOpResult res = watcher->result();
        if (m_closingSession || gen != m_asyncGen) return;
        m_connecting = false;
        m_attachingSessionId.clear();
        if (!res.ok) {
            cancelReplay();
            if (res.displaced) {
                m_sessionId = sessionId;
                m_lastError = res.error;
                pauseForDisplacement();
                return;
            }
            m_legacyDaemon = res.legacyDaemon;
            m_versionMismatch = res.versionMismatch;
            m_lastError = res.error;
            emit attachFailed(m_lastError);
            return;
        }
        m_fd = res.fd.release();
        m_inbuf = std::move(res.inbuf);
        m_sessionId = res.sessionId;
        m_pid = res.pid;
        m_attachedExited = res.attachedExited;
        m_attachedAgentState = res.attachedAgentState;
        m_exited = false;
        beginReplay(res.replayBytes);
        startAsyncIO();
        if (m_lastCols != res.initialCols || m_lastRows != res.initialRows ||
            m_lastPixelWidth != res.initialPixelWidth || m_lastPixelHeight != res.initialPixelHeight) {
            sendAsync(cortlandd::encodeResize(m_lastCols, m_lastRows, m_lastPixelWidth, m_lastPixelHeight));
        }
        if (!m_reconnectPendingInput.isEmpty()) {
            const QByteArray queued = std::move(m_reconnectPendingInput);
            m_reconnectPendingInput.clear();
            sendAsync(cortlandd::encodeFrame(cortlandd::FrameType::Input, queued));
        }
        emit attached();
    });
    watcher->setFuture(QtConcurrent::run([sock, ctrlSock, bin, autoStart, wantBuild, protoVer, timeoutMs, attachFrame,
                                          sessionId, cols, rows, pixelWidth, pixelHeight, cancel]() -> AsyncOpResult {
        AsyncOpResult out;
        out.isStart = false;
        out.sock = sock;
        out.initialCols = cols;
        out.initialRows = rows;
        out.initialPixelWidth = pixelWidth;
        out.initialPixelHeight = pixelHeight;

        ConnectResult cr = connectAndHandshakeWorker(sock, ctrlSock, bin, /*allowAutoStart=*/false, autoStart,
                                                     wantBuild, protoVer, timeoutMs, cancel.get());
        if (!cr.ok) {
            out.legacyDaemon = cr.legacyDaemon;
            out.versionMismatch = cr.versionMismatch;
            out.error = cr.error;
            return out;
        }
        if (!writeAllSyncFd(cr.fd.get(), attachFrame, std::min(timeoutMs, 2000), cancel.get())) {
            out.error = QStringLiteral("failed to send Attach to cortlandd");
            return out;
        }
        cortlandd::Frame reply;
        if (!readFrameSyncFd(cr.fd.get(), cr.inbuf, reply, timeoutMs, cancel.get()) ||
            reply.type != cortlandd::FrameType::Attached) {
            out.error = QStringLiteral("did not receive Attached from cortlandd");
            return out;
        }
        const QJsonObject obj = QJsonDocument::fromJson(reply.payload).object();
        if (!obj.value(QStringLiteral("ok")).toBool(false)) {
            out.displaced = obj.value(QStringLiteral("displaced")).toBool(false);
            out.error = obj.value(QStringLiteral("error")).toString(QStringLiteral("attach failed"));
            return out;
        }
        out.ok = true;
        out.fd = std::move(cr.fd);
        out.inbuf = std::move(cr.inbuf);
        out.sessionId = obj.value(QStringLiteral("sessionId")).toString(sessionId);
        out.pid = pid_t(obj.value(QStringLiteral("pid")).toInteger(0));
        out.attachedExited = obj.value(QStringLiteral("exited")).toBool(false);
        out.replayBytes = attachedReplayBytes(obj);
        out.attachedAgentState = obj.value(QStringLiteral("agentState")).toObject();
        return out;
    }));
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
        if (m_replaying) {
            // Muting ends once the replay the daemon announced has been fed,
            // even if ReplayDone is still unread; while it is still arriving,
            // the fallback timer starts over.
            if (m_replayRemaining >= 0) {
                m_replayRemaining -= frame.payload.size();
                if (m_replayRemaining <= 0) {
                    finishReplay();
                    break;
                }
            }
            if (m_replayTimer) m_replayTimer->start(replayTimeoutMs());
        }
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
        finishReplay();
        break;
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
        if (!m_exited && !m_closingSession && !m_paused) {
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

QString DaemonPty::defaultWindowToken() {
    QMutexLocker lock(&g_windowTokenMutex);
    return g_defaultWindowToken;
}

void DaemonPty::setDefaultWindowToken(const QString& token) {
    QMutexLocker lock(&g_windowTokenMutex);
    g_defaultWindowToken = token;
}

void DaemonPty::pauseForDisplacement() {
    if (m_paused) return;
    m_paused = true;
    m_pausedSpawnGen = (m_connecting && m_sessionId.isEmpty() && m_spawnGen == m_asyncGen) ? m_spawnGen : 0;
    m_reconnecting = false;
    m_reconnectInFlight = false;
    m_forceReplayOnReconnect = false;
    ++m_asyncGen;
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    if (m_reconnectTimer) m_reconnectTimer->stop();
    m_reconnectPendingInput.clear();
    closeSocket();
}

void DaemonPty::resumeFromDisplacement() {
    if (!m_paused) return;
    m_paused = false;
    if (m_respawnOnResume && m_sessionId.isEmpty() && !m_closingSession) {
        startAsync(m_lastSpawn.program, m_lastSpawn.args, m_lastSpawn.workingDirectory, m_lastSpawn.environment,
                   m_lastCols, m_lastRows, m_lastPixelWidth, m_lastPixelHeight);
        return;
    }
    if (m_exited || m_closingSession || m_sessionId.isEmpty()) return;
    m_forceReplayOnReconnect = true;
    beginReconnect();
}

void DaemonPty::beginReconnect() {
    if (m_paused || m_reconnecting || m_exited || m_closingSession) return;
    m_reconnecting = true;
    m_reconnectDeadline.start();
    m_reconnectBackoffMs = 20;
    if (RemoteTransport* rt = remoteTransport()) {
        // Remote mode: drop any buffered input and wait for RemoteTransport::connected()
        // rather than timing out after 5s during laptop sleep.
        m_reconnectPendingInput.clear();
        if (!m_remoteReconnectHooked) {
            m_remoteReconnectHooked = true;
            connect(rt, &RemoteTransport::connected, this, [this] {
                if (!m_paused && m_reconnecting && !m_exited && !m_closingSession) attemptReconnect();
            });
        }
        if (rt->isConnected()) {
            if (!m_reconnectTimer) {
                m_reconnectTimer = new QTimer(this);
                m_reconnectTimer->setSingleShot(true);
                connect(m_reconnectTimer, &QTimer::timeout, this, &DaemonPty::attemptReconnect);
            }
            m_reconnectTimer->start(m_reconnectBackoffMs);
        }
        return;
    }
    if (!m_reconnectTimer) {
        m_reconnectTimer = new QTimer(this);
        m_reconnectTimer->setSingleShot(true);
        connect(m_reconnectTimer, &QTimer::timeout, this, &DaemonPty::attemptReconnect);
    }
    m_reconnectTimer->start(m_reconnectBackoffMs);
}

void DaemonPty::attemptReconnect() {
    if (m_paused || !m_reconnecting || m_reconnectInFlight || m_exited || m_closingSession) return;
    const bool remote = isRemoteMode();
    if (remote && !remoteTransport()->isConnected()) return;
    m_reconnectInFlight = true;
    const QString sock = socketPath();
    const QString sid = m_sessionId;
    const uint32_t protoVer = m_protocolVersion;
    const int cols = m_lastCols;
    const int rows = m_lastRows;
    const int pxW = m_lastPixelWidth;
    const int pxH = m_lastPixelHeight;
    const pid_t fallbackPid = m_pid;
    const int timeoutMs = std::min(remote ? 5000 : 2000, ioTimeoutMs());
    const bool wantReplay = remote || m_forceReplayOnReconnect;

    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    const uint64_t gen = ++m_asyncGen;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_cancelFlag = cancel;

    QJsonObject req;
    req[QStringLiteral("sessionId")] = sid;
    req[QStringLiteral("cols")] = cols;
    req[QStringLiteral("rows")] = rows;
    req[QStringLiteral("pixelWidth")] = pxW;
    req[QStringLiteral("pixelHeight")] = pxH;
    // Remote reconnect and post-displacement take-back replay missed output.
    req[QStringLiteral("replay")] = wantReplay;
    const QString winTok = !m_windowToken.isEmpty() ? m_windowToken : defaultWindowToken();
    if (!winTok.isEmpty()) req[QStringLiteral("windowToken")] = winTok;
    if (m_keepHeadless) req[QStringLiteral("keepHeadless")] = true;
    const QByteArray attachFrame = cortlandd::encodeJsonFrame(cortlandd::FrameType::Attach, req);

    auto* watcher = new QFutureWatcher<ReconnectResult>(this);
    connect(watcher, &QFutureWatcher<ReconnectResult>::finished, this, [this, watcher, gen, remote, wantReplay] {
        watcher->deleteLater();
        m_reconnectInFlight = false;
        ReconnectResult res = watcher->result();
        if (gen != m_asyncGen || m_paused || !m_reconnecting || m_exited || m_closingSession) return;

        if (res.ok) {
            m_fd = res.fd.release();
            m_inbuf = std::move(res.inbuf);
            m_pid = res.pid;
            m_reconnecting = false;
            m_forceReplayOnReconnect = false;
            beginReplay(res.replayBytes);
            if (wantReplay) emit reconnectedWithReplay();
            startAsyncIO();
            if (m_lastCols != res.initialCols || m_lastRows != res.initialRows ||
                m_lastPixelWidth != res.initialPixelWidth || m_lastPixelHeight != res.initialPixelHeight) {
                sendAsync(cortlandd::encodeResize(m_lastCols, m_lastRows, m_lastPixelWidth, m_lastPixelHeight));
            }
            if (!remote && !m_reconnectPendingInput.isEmpty()) {
                const QByteArray queued = std::move(m_reconnectPendingInput);
                m_reconnectPendingInput.clear();
                sendAsync(cortlandd::encodeFrame(cortlandd::FrameType::Input, queued));
            }
            cortlandd::logMessage(QStringLiteral("daemonpty"),
                                  QStringLiteral("reconnected session %1 on %2").arg(m_sessionId, res.sock));
            return;
        }
        if (res.displaced) {
            m_lastError = res.reason;
            pauseForDisplacement();
            return;
        }
        if (res.explicitReject) {
            m_reconnecting = false;
            m_reconnectPendingInput.clear();
            m_exited = true;
            cortlandd::logMessage(QStringLiteral("daemonpty"),
                                  QStringLiteral("reconnect rejected for %1: %2").arg(m_sessionId, res.reason));
            emit finished(-1);
            return;
        }
        if (remote) {
            if (remoteTransport() && remoteTransport()->isConnected()) {
                m_reconnectBackoffMs = std::min(m_reconnectBackoffMs * 2, 1000);
                if (!m_reconnectTimer) {
                    m_reconnectTimer = new QTimer(this);
                    m_reconnectTimer->setSingleShot(true);
                    connect(m_reconnectTimer, &QTimer::timeout, this, &DaemonPty::attemptReconnect);
                }
                m_reconnectTimer->start(m_reconnectBackoffMs);
            }
            return;
        }
        if (m_reconnectDeadline.elapsed() < kReconnectTimeoutMs) {
            m_reconnectBackoffMs = std::min(m_reconnectBackoffMs * 2, 500);
            if (m_reconnectTimer) m_reconnectTimer->start(m_reconnectBackoffMs);
            return;
        }
        m_reconnecting = false;
        m_reconnectPendingInput.clear();
        m_exited = true;
        cortlandd::logMessage(QStringLiteral("daemonpty"),
                              QStringLiteral("reconnect timed out for session %1 on %2").arg(m_sessionId, res.sock));
        emit finished(-1);
    });
    watcher->setFuture(QtConcurrent::run([sock, protoVer, attachFrame, cols, rows, pxW, pxH, fallbackPid, timeoutMs,
                                          cancel]() -> ReconnectResult {
        ReconnectResult out;
        out.sock = sock;
        out.initialCols = cols;
        out.initialRows = rows;
        out.initialPixelWidth = pxW;
        out.initialPixelHeight = pxH;
        out.pid = fallbackPid;
        int err = 0;
        const int fd = connectDaemonFd(sock, err, std::min(timeoutMs, 2000), cancel.get());
        if (fd < 0) return out;
        OwnedFd owned(fd);
        QByteArray inbuf;
        const HandshakeInfo hs = performHandshake(owned.get(), inbuf, protoVer, std::min(timeoutMs, 2000), cancel.get());
        if (!hs.ok) return out;
        if (!writeAllSyncFd(owned.get(), attachFrame, timeoutMs, cancel.get())) return out;
        cortlandd::Frame reply;
        if (!readFrameSyncFd(owned.get(), inbuf, reply, timeoutMs, cancel.get()) ||
            reply.type != cortlandd::FrameType::Attached) {
            return out;
        }
        const QJsonObject obj = QJsonDocument::fromJson(reply.payload).object();
        if (obj.value(QStringLiteral("ok")).toBool(false)) {
            out.ok = true;
            out.fd = std::move(owned);
            out.inbuf = std::move(inbuf);
            out.pid = pid_t(obj.value(QStringLiteral("pid")).toInteger(fallbackPid));
            out.replayBytes = attachedReplayBytes(obj);
            return out;
        }
        out.displaced = obj.value(QStringLiteral("displaced")).toBool(false);
        out.explicitReject = !out.displaced;
        out.reason = obj.value(QStringLiteral("error")).toString(QStringLiteral("attach failed"));
        return out;
    }));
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
            if (!m_paused && !m_exited && !m_closingSession && !m_sessionId.isEmpty()) beginReconnect();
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
    if (len == 0 || m_paused) return;
    if (m_reconnecting && isRemoteMode()) {
        // Drop keystrokes typed while a remote window is disconnected so stale
        // input is never replayed into an agent minutes later.
        return;
    }
    if (m_connecting || m_reconnecting) {
        if (m_reconnectPendingInput.size() + qsizetype(len) <= kMaxPendingWrite)
            m_reconnectPendingInput.append(data, qsizetype(len));
        return;
    }
    if (m_fd < 0) return;
    if (!sendAsync(cortlandd::encodeFrame(cortlandd::FrameType::Input, data, qsizetype(len))) && m_reconnecting &&
        !isRemoteMode()) {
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
    const bool wasPaused = m_paused;
    m_paused = false;
    ++m_asyncGen;
    if (m_closeFlag) m_closeFlag->store(true, std::memory_order_relaxed);
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    if (m_reconnectTimer) m_reconnectTimer->stop();
    const bool wasReconnecting = m_reconnecting;
    const bool wasConnecting = m_connecting;
    const QString attachingSid = std::exchange(m_attachingSessionId, QString());
    m_connecting = false;
    m_reconnecting = false;
    m_reconnectInFlight = false;
    m_forceReplayOnReconnect = false;
    m_reconnectPendingInput.clear();
    if (wasPaused) {
        closeSocket();
        m_exited = true;
        return;
    }
    if (m_fd >= 0) {
        const QByteArray killFrame = cortlandd::encodeFrame(cortlandd::FrameType::Kill);
        if (writeAllSync(killFrame, 500)) {
            // Wait briefly for the Ack so the daemon finishes killing before
            // we close, past the session's output still on its way.
            QElapsedTimer waited;
            waited.start();
            cortlandd::Frame frame;
            while (waited.elapsed() < 500 && readFrameSync(frame, int(500 - waited.elapsed())) &&
                   frame.type != cortlandd::FrameType::Ack) {
            }
        }
        closeSocket();
    } else if (wasReconnecting && !m_sessionId.isEmpty()) {
        const QString sid = m_sessionId;
        const QString sock = socketPath();
        (void)QtConcurrent::run([sid, sock] { DaemonPty::killSession(sid, sock); });
    } else if (wasConnecting && !attachingSid.isEmpty()) {
        // Closed while still attaching: no fd and no m_sessionId yet, but the
        // session we were attaching to is the pane's, so kill it.
        const QString sock = socketPath();
        (void)QtConcurrent::run([attachingSid, sock] { DaemonPty::killSession(attachingSid, sock); });
    }
    m_exited = true;
}

void DaemonPty::beginReplay(qint64 expectedBytes) {
    m_replaying = true;
    m_replayRemaining = expectedBytes;
    if (expectedBytes == 0) {
        // Nothing to replay: answer the terminal's queries from the start.
        finishReplay();
        return;
    }
    if (!m_replayTimer) {
        m_replayTimer = new QTimer(this);
        m_replayTimer->setSingleShot(true);
        connect(m_replayTimer, &QTimer::timeout, this, &DaemonPty::onReplayTimeout);
    }
    m_replayTimer->start(replayTimeoutMs());
}

void DaemonPty::onReplayTimeout() {
    // Only a fallback for a daemon that never says the replay is over. A busy
    // window may not have read this pane's replay yet: while some of it waits
    // unread, keep muting.
    if (!m_replaying) return;
    int unread = 0;
    if (!m_inbuf.isEmpty() || (m_fd >= 0 && ::ioctl(m_fd, FIONREAD, &unread) == 0 && unread > 0)) {
        m_replayTimer->start(replayTimeoutMs());
        return;
    }
    finishReplay();
}

void DaemonPty::finishReplay() {
    if (m_replayTimer) m_replayTimer->stop();
    m_replayRemaining = -1;
    if (!m_replaying) return;
    m_replaying = false;
    emit replayDone();
}

void DaemonPty::cancelReplay() {
    if (m_replayTimer) m_replayTimer->stop();
    m_replaying = false;
    m_replayRemaining = -1;
}

void DaemonPty::closeSocket() {
    cancelReplay();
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

pid_t DaemonPty::foregroundPgrp() const {
    if (isRemoteMode()) return -1;
    return ptyutil::foregroundPgrpForPid(m_pid);
}

QString DaemonPty::foregroundWorkingDirectory() const {
    if (isRemoteMode()) return {};
    return ptyutil::workingDirectoryForPgrp(foregroundPgrp(), m_pid);
}

QString DaemonPty::foregroundProcessName() const {
    if (isRemoteMode()) return {};
    return ptyutil::processNameForPgrp(foregroundPgrp(), m_pid);
}
