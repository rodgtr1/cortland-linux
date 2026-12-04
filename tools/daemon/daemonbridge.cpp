#include "daemonbridge.h"

#include "daemonprotocol.h"
#include "pathutil.h"
#include "remotemux.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QSysInfo>
#include <QThread>
#include <QVector>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace cortlandd {
namespace {

constexpr qsizetype kMaxStdoutBacklog = 4 * 1024 * 1024;
// Flow control: while any channel has more than kChannelHighWater queued for
// cortlandd, stop reading stdin (backpressure through ssh to the window), and
// read again once all are under kChannelLowWater.
constexpr qsizetype kChannelHighWater = 4 * 1024 * 1024;
constexpr qsizetype kChannelLowWater = 1 * 1024 * 1024;
// Read at most this much from stdin before decoding, so a pause takes effect
// within one read.
constexpr qsizetype kMaxStdinRead = 1024 * 1024;
// Last resorts only: a channel this far behind is closed, and so is one
// still over the high-water mark when no channel has taken a byte for this
// long, so one stuck cortlandd connection can't hold stdin paused forever.
constexpr qsizetype kMaxChannelOutbox = 64 * 1024 * 1024;
constexpr qint64 kStalledChannelMs = 60000;
// While stdin is paused the window's Pings go unread: tell it the bridge is
// still there this often.
constexpr qint64 kPausedKeepaliveMs = 1000;

void setNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int connectUnixNow(const QString& path, int& outErrno) {
    outErrno = 0;
    const QByteArray encoded = QFile::encodeName(path);
    sockaddr_un addr{};
    if (encoded.isEmpty() || encoded.size() >= qsizetype(sizeof(addr.sun_path))) {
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
        pollfd p{fd, POLLOUT, 0};
        const int prc = ::poll(&p, 1, 1000);
        if (prc <= 0) {
            outErrno = prc == 0 ? ETIMEDOUT : errno;
            ::close(fd);
            return -1;
        }
        int soErr = 0;
        socklen_t len = sizeof(soErr);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
            outErrno = soErr ? soErr : errno;
            ::close(fd);
            return -1;
        }
    }
    return fd;
}

bool tryStartViaSystemdRun(const QString& daemonBin, const QString& socketPath, const QString& controlSocketPath,
                           const QString& configPath, bool takeover = false, bool remoteManaged = false) {
    const QString systemdRun = QStandardPaths::findExecutable(QStringLiteral("systemd-run"));
    if (systemdRun.isEmpty()) return false;

    const QString unitName = takeover ? QStringLiteral("cortlandd-upgrade-%1").arg(::getpid())
                                      : QStringLiteral("cortlandd");
    QStringList args{
        QStringLiteral("--user"),
        QStringLiteral("--unit=") + unitName,
        QStringLiteral("--service-type=simple"),
        QStringLiteral("--collect"),
    };
    // systemd-run's user-manager environment can be thin (missing PATH entries,
    // SHELL, LANG, etc.); forward the bridge's non-Cortland environment so
    // serverPrepare panes inherit a full remote login environment.
    const QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString& key : env.keys()) {
        if (!shouldForwardSystemdEnvVar(key)) continue;
        const QString val = env.value(key);
        if (val.contains(QChar::Null)) continue;
        args << (QStringLiteral("--setenv=") + key + QLatin1Char('=') + val);
    }
    args << QStringLiteral("--") << daemonBin << QStringLiteral("--socket") << socketPath;
    if (!controlSocketPath.isEmpty()) {
        args << QStringLiteral("--control-socket") << controlSocketPath;
    } else {
        args << QStringLiteral("--no-control-socket");
    }
    if (!configPath.isEmpty()) {
        args << QStringLiteral("--config") << configPath;
    }
    if (takeover) {
        args << QStringLiteral("--takeover");
    }
    if (remoteManaged) {
        args << QStringLiteral("--remote-managed");
    }

    QProcess proc;
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start(systemdRun, args);
    if (!proc.waitForFinished(3000)) {
        proc.kill();
        proc.waitForFinished(500);
        return false;
    }
    return proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
}

bool spawnDetachedDaemon(const QString& daemonBin, const QString& socketPath, const QString& controlSocketPath,
                         const QString& configPath, bool takeover = false, bool remoteManaged = false) {
    QVector<QByteArray> storage;
    storage.push_back(QFile::encodeName(daemonBin));
    storage.push_back("--socket");
    storage.push_back(QFile::encodeName(socketPath));
    if (!controlSocketPath.isEmpty()) {
        storage.push_back("--control-socket");
        storage.push_back(QFile::encodeName(controlSocketPath));
    } else {
        storage.push_back("--no-control-socket");
    }
    if (!configPath.isEmpty()) {
        storage.push_back("--config");
        storage.push_back(QFile::encodeName(configPath));
    }
    if (takeover) {
        storage.push_back("--takeover");
    }
    if (remoteManaged) {
        storage.push_back("--remote-managed");
    }
    QVector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (QByteArray& s : storage) argv.push_back(s.data());
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        ::signal(SIGHUP, SIG_IGN);
        ::setsid();
        const pid_t pid2 = ::fork();
        if (pid2 < 0) ::_exit(1);
        if (pid2 > 0) ::_exit(0);
        ::signal(SIGHUP, SIG_IGN);
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, 0);
            ::dup2(devnull, 1);
            ::dup2(devnull, 2);
            if (devnull > 2) ::close(devnull);
        }
        // Close any inherited fds beyond stdio so SSH pipes never stay open.
        long maxFd = ::sysconf(_SC_OPEN_MAX);
        if (maxFd < 3 || maxFd > 4096) maxFd = 4096;
        for (int fd = 3; fd < int(maxFd); ++fd) ::close(fd);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool probeLingerEnabled() {
    const QString loginctl = QStandardPaths::findExecutable(QStringLiteral("loginctl"));
    if (loginctl.isEmpty()) return false;
    QString user = qEnvironmentVariable("USER");
    if (user.isEmpty()) {
        if (const passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_name) {
            user = QString::fromLocal8Bit(pw->pw_name);
        }
    }
    if (user.isEmpty()) return false;

    QProcess proc;
    proc.start(loginctl, {QStringLiteral("show-user"), user, QStringLiteral("-p"), QStringLiteral("Linger")});
    if (!proc.waitForFinished(1500)) {
        proc.kill();
        proc.waitForFinished(200);
        return false;
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) return false;
    const QString out = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
    return out.contains(QStringLiteral("Linger=yes"), Qt::CaseInsensitive);
}

bool probeKillUserProcesses() {
    const QString busctl = QStandardPaths::findExecutable(QStringLiteral("busctl"));
    if (busctl.isEmpty()) return false;

    QProcess proc;
    proc.start(busctl, {QStringLiteral("get-property"), QStringLiteral("org.freedesktop.login1"),
                        QStringLiteral("/org/freedesktop/login1"), QStringLiteral("org.freedesktop.login1.Manager"),
                        QStringLiteral("KillUserProcesses")});
    if (!proc.waitForFinished(1500)) {
        proc.kill();
        proc.waitForFinished(200);
        return false;
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) return false;
    const QString out = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
    return out == QLatin1String("b true") || out.contains(QStringLiteral(" true"), Qt::CaseInsensitive);
}

int connectOrStartDaemon(const QString& socketPath, const QString& controlSocketPath, const QString& configPath,
                         bool customSocket, BridgeStartMethod startMethod, bool remoteManaged, QString& errOut) {
    int err = 0;
    int fd = connectUnixNow(socketPath, err);
    if (fd >= 0) return fd;

    const QString daemonBin = QCoreApplication::applicationFilePath();
    const bool managed = remoteManaged || isManagedRemoteBinary(daemonBin);
    bool started = false;
    if (!customSocket && startMethod == BridgeStartMethod::SystemdRun) {
        started = tryStartViaSystemdRun(daemonBin, socketPath, controlSocketPath, configPath, false, managed);
    }
    if (!started) {
        started = spawnDetachedDaemon(daemonBin, socketPath, controlSocketPath, configPath, false, managed);
    }
    if (!started) {
        errOut = QStringLiteral("failed to auto-start cortlandd on remote host");
        return -1;
    }

    QElapsedTimer deadline;
    deadline.start();
    while (deadline.elapsed() < 3000) {
        fd = connectUnixNow(socketPath, err);
        if (fd >= 0) return fd;
        QThread::msleep(25);
    }
    errOut = QStringLiteral("cortlandd did not start listening on %1: %2")
                 .arg(socketPath, QString::fromLocal8Bit(std::strerror(err)));
    return -1;
}

struct BridgeChannel {
    uint32_t id = 0;
    int fd = -1;
    QByteArray outbox;
    qsizetype outboxOffset = 0;
};

}  // namespace

bool isManagedRemoteBinary(const QString& binaryPath) {
    if (binaryPath.isEmpty()) return false;
    const QString home = QDir::homePath();
    if (home.isEmpty() || home == QLatin1String("/")) return false;
    const QString rawBase = QDir::cleanPath(home + QStringLiteral("/.local/share/cortland/remote"));
    const QString canonBase = QFileInfo(rawBase).canonicalFilePath();
    const QString base = canonBase.isEmpty() ? rawBase : canonBase;
    const QString canonBin = QFileInfo(binaryPath).canonicalFilePath();
    const QString bin = canonBin.isEmpty() ? QDir::cleanPath(binaryPath) : canonBin;
    return bin != base && pathutil::isWithin(bin, base);
}

int runBridge(const QString& socketPath, const QString& controlSocketPath, const QString& configPath,
              bool customSocket, bool noLingerCheck, bool remoteManaged) {
    setNonBlocking(STDIN_FILENO);
    setNonBlocking(STDOUT_FILENO);

    QByteArray stdinBuf;
    QByteArray stdoutBuf;
    qsizetype stdoutOffset = 0;
    QHash<uint32_t, BridgeChannel> channels;
    QVector<uint32_t> channelOrder;
    int rrCursor = 0;

    auto queueStdout = [&](const QByteArray& bytes) {
        if (stdoutOffset > 0 && stdoutOffset == stdoutBuf.size()) {
            stdoutBuf.clear();
            stdoutOffset = 0;
        } else if (stdoutOffset > 65536) {
            stdoutBuf.remove(0, stdoutOffset);
            stdoutOffset = 0;
        }
        stdoutBuf.append(bytes);
    };

    auto closeChannel = [&](uint32_t id, bool notifyClient) {
        auto it = channels.find(id);
        if (it == channels.end()) return;
        if (it->fd >= 0) ::close(it->fd);
        channels.erase(it);
        channelOrder.removeOne(id);
        if (notifyClient) queueStdout(encodeMux(id, MuxOp::Close));
    };

    BridgeStartDecision startDecision;
    if (!customSocket && !noLingerCheck) {
        startDecision =
            chooseBridgeStartStrategy(probeLingerEnabled(), probeKillUserProcesses(), QSysInfo::machineHostName());
        if (!startDecision.warning.isEmpty()) {
            queueStdout(encodeMux(0, MuxOp::Notice, startDecision.warning.toUtf8()));
        }
    }

    bool running = true;
    bool stdinPaused = false;
    QElapsedTimer keepalive;
    keepalive.start();
    QElapsedTimer lastChannelDrain;
    lastChannelDrain.start();
    while (running) {
        qsizetype maxChannelPending = 0;
        for (const BridgeChannel& ch : std::as_const(channels)) {
            maxChannelPending = std::max(maxChannelPending, ch.outbox.size() - ch.outboxOffset);
        }
        if (!stdinPaused && maxChannelPending >= kChannelHighWater) stdinPaused = true;
        else if (stdinPaused && maxChannelPending <= kChannelLowWater) stdinPaused = false;
        if (stdinPaused && keepalive.elapsed() >= kPausedKeepaliveMs) {
            keepalive.restart();
            queueStdout(encodeMux(0, MuxOp::Pong));
        }
        if (!stdinPaused) {
            lastChannelDrain.restart();
        } else if (lastChannelDrain.elapsed() >= kStalledChannelMs) {
            QVector<uint32_t> stalled;
            for (const BridgeChannel& ch : std::as_const(channels)) {
                if (ch.outbox.size() - ch.outboxOffset >= kChannelHighWater) stalled.push_back(ch.id);
            }
            for (uint32_t id : stalled) closeChannel(id, true);
            stdinPaused = false;
        }

        const qsizetype stdoutPending = stdoutBuf.size() - stdoutOffset;
        const bool throttleReads = stdoutPending >= kMaxStdoutBacklog;

        QVector<pollfd> pfds;
        pfds.reserve(2 + channelOrder.size());
        pfds.push_back(pollfd{STDIN_FILENO, short(stdinPaused ? 0 : POLLIN), 0});
        pfds.push_back(pollfd{STDOUT_FILENO, short(stdoutPending > 0 ? POLLOUT : 0), 0});

        const int nCh = channelOrder.size();
        const int startIdx = nCh > 0 ? (rrCursor % nCh) : 0;
        QVector<uint32_t> polledChannels;
        polledChannels.reserve(nCh);
        for (int i = 0; i < nCh; ++i) {
            const uint32_t cid = channelOrder[(startIdx + i) % nCh];
            const auto& ch = channels[cid];
            short ev = 0;
            if (!throttleReads) ev |= POLLIN;
            if (ch.outbox.size() > ch.outboxOffset) ev |= POLLOUT;
            pfds.push_back(pollfd{ch.fd, ev, 0});
            polledChannels.push_back(cid);
        }

        const int prc = ::poll(pfds.data(), nfds_t(pfds.size()), 1000);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;

        // 1. Flush stdout first to clear backlog.
        if (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            break;
        }
        if ((pfds[1].revents & POLLOUT) && stdoutBuf.size() > stdoutOffset) {
            while (stdoutBuf.size() > stdoutOffset) {
                const ssize_t n = ::write(STDOUT_FILENO, stdoutBuf.constData() + stdoutOffset,
                                          size_t(stdoutBuf.size() - stdoutOffset));
                if (n > 0) {
                    stdoutOffset += n;
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                running = false;
                break;
            }
            if (stdoutOffset == stdoutBuf.size()) {
                stdoutBuf.clear();
                stdoutOffset = 0;
            }
        }
        if (!running) break;

        // 2. Read incoming mux packets from stdin.
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buf[65536];
            qsizetype readThisPass = 0;
            while (readThisPass < kMaxStdinRead) {
                const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
                if (n > 0) {
                    readThisPass += n;
                    stdinBuf.append(buf, n);
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                // EOF or fatal error on stdin: SSH disconnected. Exit cleanly.
                running = false;
                break;
            }
            while (running) {
                MuxPacket pkt;
                const MuxDecodeResult res = decodeMux(stdinBuf, pkt);
                if (res == MuxDecodeResult::NeedMore) break;
                if (res == MuxDecodeResult::Invalid) {
                    running = false;
                    break;
                }
                switch (pkt.op) {
                case MuxOp::Open: {
                    if (pkt.channel == 0 || channels.contains(pkt.channel)) {
                        queueStdout(encodeMuxOpenAck(pkt.channel, false, QStringLiteral("invalid or duplicate channel")));
                        break;
                    }
                    QString err;
                    // Security: Open carries no path; strictly connect to our own socketPath.
                    const int cfd = connectOrStartDaemon(socketPath, controlSocketPath, configPath, customSocket,
                                                         startDecision.method, remoteManaged, err);
                    if (cfd < 0) {
                        queueStdout(encodeMuxOpenAck(pkt.channel, false, err));
                        break;
                    }
                    channels.insert(pkt.channel, BridgeChannel{pkt.channel, cfd, {}, 0});
                    channelOrder.push_back(pkt.channel);
                    queueStdout(encodeMuxOpenAck(pkt.channel, true));
                    break;
                }
                case MuxOp::Data: {
                    auto it = channels.find(pkt.channel);
                    if (it == channels.end()) break;
                    const qsizetype pending = it->outbox.size() - it->outboxOffset;
                    if (pending + pkt.payload.size() > kMaxChannelOutbox) {
                        closeChannel(pkt.channel, true);
                        break;
                    }
                    if (it->outboxOffset > 0 && it->outboxOffset == it->outbox.size()) {
                        it->outbox.clear();
                        it->outboxOffset = 0;
                    }
                    it->outbox.append(pkt.payload);
                    break;
                }
                case MuxOp::Close:
                    closeChannel(pkt.channel, false);
                    break;
                case MuxOp::Ping:
                    queueStdout(encodeMux(0, MuxOp::Pong, pkt.payload));
                    break;
                case MuxOp::Pong:
                case MuxOp::OpenAck:
                case MuxOp::Notice:
                    break;
                }
            }
        }
        if (!running) break;

        // 3. Pump channel sockets (round-robin slices for fairness).
        QVector<uint32_t> toClose;
        for (int i = 0; i < polledChannels.size(); ++i) {
            const uint32_t cid = polledChannels[i];
            auto it = channels.find(cid);
            if (it == channels.end()) continue;
            const short rev = pfds[2 + i].revents;

            if ((rev & POLLOUT) && it->outbox.size() > it->outboxOffset) {
                while (it->outbox.size() > it->outboxOffset) {
                    const ssize_t n = ::send(it->fd, it->outbox.constData() + it->outboxOffset,
                                             size_t(it->outbox.size() - it->outboxOffset), MSG_NOSIGNAL);
                    if (n > 0) {
                        it->outboxOffset += n;
                        lastChannelDrain.restart();
                        continue;
                    }
                    if (n < 0 && errno == EINTR) continue;
                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                    toClose.push_back(cid);
                    break;
                }
                if (it->outboxOffset == it->outbox.size()) {
                    it->outbox.clear();
                    it->outboxOffset = 0;
                }
            }
            if (toClose.contains(cid)) continue;

            if (rev & (POLLIN | POLLHUP | POLLERR)) {
                char buf[kMuxChunkSize];
                const ssize_t n = ::recv(it->fd, buf, sizeof(buf), 0);
                if (n > 0) {
                    queueStdout(encodeMux(cid, MuxOp::Data, buf, n));
                } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    toClose.push_back(cid);
                }
            }
        }
        for (uint32_t cid : toClose) closeChannel(cid, true);
        if (!channelOrder.isEmpty()) rrCursor = (rrCursor + 1) % channelOrder.size();

        // Opportunistically flush newly queued stdout packets immediately.
        while (running && stdoutBuf.size() > stdoutOffset) {
            const ssize_t n = ::write(STDOUT_FILENO, stdoutBuf.constData() + stdoutOffset,
                                      size_t(stdoutBuf.size() - stdoutOffset));
            if (n > 0) {
                stdoutOffset += n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            running = false;
            break;
        }
        if (stdoutOffset == stdoutBuf.size()) {
            stdoutBuf.clear();
            stdoutOffset = 0;
        }
    }

    for (auto it = channels.begin(); it != channels.end(); ++it) {
        if (it->fd >= 0) ::close(it->fd);
    }
    return 0;
}

int runSessionCount(const QString& socketPath) {
    int err = 0;
    const int fd = connectUnixNow(socketPath, err);
    if (fd < 0) {
        std::printf("0\n");
        return 0;
    }
    const QByteArray hello = encodeHello(kProtocolVersion);
    Frame ack;
    uint32_t srvVer = 0;
    bool ok = false;
    QString errMsg;
    if (!writeAllFd(fd, hello.constData(), hello.size(), 2000) || !readFrameExactFd(fd, ack, 2000) ||
        ack.type != FrameType::HelloAck || !decodeHelloAck(ack.payload, srvVer, ok, errMsg) || !ok) {
        ::close(fd);
        std::printf("0\n");
        return 0;
    }
    const QByteArray listReq = encodeFrame(FrameType::List);
    Frame listResp;
    if (!writeAllFd(fd, listReq.constData(), listReq.size(), 2000) || !readFrameExactFd(fd, listResp, 2000) ||
        listResp.type != FrameType::SessionList) {
        ::close(fd);
        std::printf("0\n");
        return 0;
    }
    ::close(fd);
    int active = 0;
    const QJsonArray arr =
        QJsonDocument::fromJson(listResp.payload).object().value(QStringLiteral("sessions")).toArray();
    for (const QJsonValue& v : arr) {
        if (!v.toObject().value(QStringLiteral("exited")).toBool(false)) ++active;
    }
    std::printf("%d\n", active);
    return 0;
}

int runStopDaemon(const QString& socketPath) {
    int err = 0;
    const int fd = connectUnixNow(socketPath, err);
    if (fd < 0) return 0;

    ucred cred{};
    socklen_t credLen = sizeof(cred);
    const bool havePeer = (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &credLen) == 0);

    const QByteArray hello = encodeHello(kProtocolVersion);
    Frame ack;
    uint32_t srvVer = 0;
    bool ok = false;
    QString errMsg;
    if (writeAllFd(fd, hello.constData(), hello.size(), 2000) && readFrameExactFd(fd, ack, 2000) &&
        ack.type == FrameType::HelloAck && decodeHelloAck(ack.payload, srvVer, ok, errMsg) && ok) {
        const QByteArray killReq = encodeFrame(FrameType::KillAll);
        Frame killResp;
        if (writeAllFd(fd, killReq.constData(), killReq.size(), 2000)) {
            readFrameExactFd(fd, killResp, 2000);
        }
    }
    ::close(fd);

    if (havePeer && cred.uid == ::getuid() && cred.pid > 0) {
        ::kill(cred.pid, SIGTERM);
        QElapsedTimer deadline;
        deadline.start();
        while (deadline.elapsed() < 3000) {
            if (::kill(cred.pid, 0) < 0 && errno == ESRCH) return 0;
            QThread::msleep(25);
        }
        ::kill(cred.pid, SIGKILL);
    }
    return 0;
}

int runTakeoverDetached(const QString& socketPath, const QString& controlSocketPath, const QString& configPath,
                        bool customSocket, bool remoteManaged) {
    const QString expectedBuildId = buildId();

    auto queryBuildId = [&socketPath](QString& outBuildId) -> bool {
        int err = 0;
        const int fd = connectUnixNow(socketPath, err);
        if (fd < 0) return false;
        const QByteArray hello = encodeHello(kProtocolVersion);
        Frame ack;
        uint32_t srvVer = 0;
        bool ok = false;
        QString errMsg;
        const bool good = writeAllFd(fd, hello.constData(), hello.size(), 1500) && readFrameExactFd(fd, ack, 1500) &&
                          ack.type == FrameType::HelloAck &&
                          decodeHelloAck(ack.payload, srvVer, ok, errMsg, &outBuildId) && ok;
        ::close(fd);
        return good;
    };

    QString currentBuildId;
    if (queryBuildId(currentBuildId) && currentBuildId == expectedBuildId) {
        std::printf("BUILD_ID=%s\n", qPrintable(currentBuildId));
        return 0;
    }

    const QString daemonBin = QCoreApplication::applicationFilePath();
    const bool managed = remoteManaged || isManagedRemoteBinary(daemonBin);
    bool started = false;
    if (!customSocket && probeLingerEnabled()) {
        started = tryStartViaSystemdRun(daemonBin, socketPath, controlSocketPath, configPath, true, managed);
    }
    if (!started) {
        started = spawnDetachedDaemon(daemonBin, socketPath, controlSocketPath, configPath, true, managed);
    }
    if (!started) {
        std::fprintf(stderr, "cortlandd: failed to spawn detached takeover daemon\n");
        return 1;
    }

    QElapsedTimer deadline;
    deadline.start();
    while (deadline.elapsed() < 5000) {
        QString seen;
        if (queryBuildId(seen) && seen == expectedBuildId) {
            std::printf("BUILD_ID=%s\n", qPrintable(seen));
            return 0;
        }
        QThread::msleep(25);
    }
    std::fprintf(stderr, "cortlandd: timed out waiting for takeover to build %s\n", qPrintable(expectedBuildId));
    return 1;
}

}  // namespace cortlandd
