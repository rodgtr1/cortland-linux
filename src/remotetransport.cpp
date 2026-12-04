#include "remotetransport.h"

#include "config.h"
#include "daemonprotocol.h"
#include "remoteinstaller.h"
#include "remotemux.h"
#include "singleinstance.h"
#include "sshhosts.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QMetaObject>
#include <QProcess>
#include <QSet>
#include <QVariantMap>
#include <QVector>
#include <QtConcurrent>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr qsizetype kMaxPipeBacklog = 4 * 1024 * 1024;
// Flow control: while any channel has more than kChannelHighWater queued for
// its local reader, stop reading the bridge's stream (backpressure through
// ssh to the remote), and read again once all are under kChannelLowWater.
constexpr qsizetype kChannelHighWater = 4 * 1024 * 1024;
constexpr qsizetype kChannelLowWater = 1 * 1024 * 1024;
// Read at most this much from the bridge before decoding, so a pause takes
// effect within one read.
constexpr qsizetype kMaxBridgeRead = 1024 * 1024;
// Last resorts only: a channel this far behind is closed, and so is one
// still over the high-water mark when no channel has taken a byte for this
// long, so one stuck reader can't hold the link paused forever.
constexpr qsizetype kMaxChannelOutbox = 64 * 1024 * 1024;
constexpr qint64 kStalledChannelMs = 60000;

void setNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

bool isSafeToken(const QString& s, bool allowSlash) {
    if (s.isEmpty() || s.startsWith(QLatin1Char('-'))) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '.' ||
                        u == '-' || u == '_' || (allowSlash && u == '/');
        if (!ok) return false;
    }
    return true;
}

}  // namespace

RemoteTransport::RemoteTransport(RemoteHostSpec spec, QObject* parent) : QObject(parent), m_spec(std::move(spec)) {}

RemoteTransport::~RemoteTransport() { stop(); }

bool RemoteTransport::isValidRemoteHost(const QString& target) {
    if (target.isEmpty() || target.startsWith(QLatin1Char('-'))) return false;
    const int at = target.indexOf(QLatin1Char('@'));
    if (at >= 0) {
        if (target.indexOf(QLatin1Char('@'), at + 1) >= 0) return false;
        const QString user = target.left(at);
        const QString host = target.mid(at + 1);
        return isSafeToken(user, false) && sshhosts::isPlausibleHost(host);
    }
    return sshhosts::isPlausibleHost(target);
}

bool RemoteTransport::isValidRemoteBin(const QString& bin) { return isSafeToken(bin, true); }

QStringList RemoteTransport::buildTransportCommand(const RemoteHostSpec& spec, QString* error) {
    const QString transport = spec.transport.isEmpty() ? QStringLiteral("ssh") : spec.transport;
    if (transport == QLatin1String("command")) {
        if (spec.command.isEmpty()) {
            if (error) *error = QStringLiteral("remote transport command is empty");
            return {};
        }
        return spec.command;
    }
    if (transport != QLatin1String("ssh")) {
        if (error) *error = QStringLiteral("unsupported remote transport: %1").arg(transport);
        return {};
    }
    if (!isValidRemoteHost(spec.host)) {
        if (error) *error = QStringLiteral("invalid remote host name: %1").arg(spec.host);
        return {};
    }
    const QString bin = spec.remoteBin.isEmpty() ? QStringLiteral("cortlandd") : spec.remoteBin;
    if (!isValidRemoteBin(bin)) {
        if (error) *error = QStringLiteral("invalid remote_bin path: %1").arg(bin);
        return {};
    }
    const bool managed = bin.contains(QStringLiteral(".local/share/cortland/remote/"));
    return {
        QStringLiteral("ssh"),
        QStringLiteral("-T"),
        QStringLiteral("-o"),
        QStringLiteral("BatchMode=yes"),
        QStringLiteral("-o"),
        QStringLiteral("ServerAliveInterval=15"),
        QStringLiteral("-o"),
        QStringLiteral("ServerAliveCountMax=3"),
        QStringLiteral("-o"),
        QStringLiteral("ConnectTimeout=10"),
        QStringLiteral("--"),
        spec.host,
        bin + (managed ? QStringLiteral(" --bridge --remote-managed") : QStringLiteral(" --bridge")),
    };
}

QList<RemoteHostSpec> RemoteTransport::parseConfiguredHosts(const QVariantList& list) {
    QList<RemoteHostSpec> out;
    for (const QVariant& v : list) {
        const QVariantMap m = v.toMap();
        RemoteHostSpec s;
        s.name = m.value(QStringLiteral("name")).toString().trimmed();
        s.transport = m.value(QStringLiteral("transport"), QStringLiteral("ssh")).toString().trimmed().toLower();
        if (s.transport.isEmpty()) s.transport = QStringLiteral("ssh");
        s.host = m.value(QStringLiteral("host")).toString().trimmed();
        s.remoteBin = m.value(QStringLiteral("remote_bin")).toString().trimmed();
        s.alwaysUpdate = m.value(QStringLiteral("always_update")).toBool();
        for (const QVariant& arg : m.value(QStringLiteral("command")).toList()) {
            const QString a = arg.toString();
            if (!a.isEmpty()) s.command << a;
        }
        if (s.name.isEmpty()) s.name = s.host;
        if (s.isValid()) out << s;
    }
    return out;
}

RemoteHostSpec RemoteTransport::resolveHost(const QString& target, const QVariantList& configuredHosts,
                                            const QString& homeDir) {
    const QString trimmed = target.trimmed();
    for (const RemoteHostSpec& s : parseConfiguredHosts(configuredHosts)) {
        if (s.name == trimmed || (!s.host.isEmpty() && s.host == trimmed)) return s;
    }
    const QString home = homeDir.isEmpty() ? QDir::homePath() : homeDir;
    for (const sshhosts::Host& h : sshhosts::load(home)) {
        if (h.alias == trimmed && sshhosts::isPlausibleHost(h.alias)) {
            RemoteHostSpec s;
            s.name = h.alias;
            s.transport = QStringLiteral("ssh");
            s.host = h.alias;
            return s;
        }
    }
    RemoteHostSpec s;
    s.name = trimmed;
    s.transport = QStringLiteral("ssh");
    s.host = trimmed;
    return s;
}

QVariantList RemoteTransport::listAvailableHosts(const QVariantList& configuredHosts, const QString& homeDir) {
    QVariantList out;
    QSet<QString> seen;
    for (const RemoteHostSpec& s : parseConfiguredHosts(configuredHosts)) {
        if (s.name.isEmpty() || seen.contains(s.name)) continue;
        seen.insert(s.name);
        const QString detail = s.transport == QLatin1String("command")
                                   ? s.command.join(QLatin1Char(' '))
                                   : (s.host != s.name ? s.host : QStringLiteral("ssh"));
        out << QVariantMap{{QStringLiteral("name"), s.name},
                           {QStringLiteral("host"), s.host},
                           {QStringLiteral("detail"), detail},
                           {QStringLiteral("alwaysUpdate"), s.alwaysUpdate},
                           {QStringLiteral("configured"), true}};
    }
    const QString home = homeDir.isEmpty() ? QDir::homePath() : homeDir;
    for (const sshhosts::Host& h : sshhosts::load(home)) {
        if (!sshhosts::isPlausibleHost(h.alias) || seen.contains(h.alias)) continue;
        seen.insert(h.alias);
        QString detail = h.hostName;
        if (!h.user.isEmpty()) detail = h.user + QLatin1Char('@') + (detail.isEmpty() ? h.alias : detail);
        out << QVariantMap{{QStringLiteral("name"), h.alias},
                           {QStringLiteral("host"), h.alias},
                           {QStringLiteral("detail"), detail},
                           {QStringLiteral("configured"), false}};
    }
    return out;
}

QString RemoteTransport::lastError() const {
    std::lock_guard<std::mutex> lock(m_stateMu);
    return m_lastError;
}

QString RemoteTransport::notice() const {
    std::lock_guard<std::mutex> lock(m_stateMu);
    return m_notice;
}

void RemoteTransport::setLastError(const QString& err) {
    {
        std::lock_guard<std::mutex> lock(m_stateMu);
        if (m_lastError == err) return;
        m_lastError = err;
    }
    QMetaObject::invokeMethod(this, [this] { emit errorChanged(); }, Qt::QueuedConnection);
}

void RemoteTransport::setPingTimingForTest(int intervalMs, int timeoutMs) {
    m_pingIntervalMs.store(std::max(20, intervalMs), std::memory_order_release);
    m_pingTimeoutMs.store(std::max(50, timeoutMs), std::memory_order_release);
}

bool RemoteTransport::start(int timeoutMs, QString* error) {
    if (m_thread.joinable()) return isConnected();
    QString cmdErr;
    m_argv = buildTransportCommand(m_spec, &cmdErr);
    if (m_argv.isEmpty()) {
        setLastError(cmdErr);
        if (error) *error = cmdErr;
        return false;
    }
    if (::pipe2(m_wakePipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        const QString err = QStringLiteral("pipe2 failed: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        setLastError(err);
        if (error) *error = err;
        return false;
    }

    m_stopping.store(false, std::memory_order_release);
    m_connected.store(false, std::memory_order_release);
    m_reconnecting.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_initMu);
        m_initDone = false;
        m_initOk = false;
        m_initError.clear();
    }

    m_thread = std::thread(&RemoteTransport::runLoop, this);

    std::unique_lock<std::mutex> lock(m_initMu);
    const bool ready = m_initCv.wait_for(lock, std::chrono::milliseconds(std::max(100, timeoutMs)),
                                         [this] { return m_initDone; });
    if (!ready) {
        const QString err = QStringLiteral("Timed out connecting to remote host %1").arg(hostName());
        setLastError(err);
        if (error) *error = err;
        lock.unlock();
        stop();
        return false;
    }
    if (!m_initOk) {
        const QString err = m_initError.isEmpty()
                                ? QStringLiteral("Failed to connect to remote host %1").arg(hostName())
                                : m_initError;
        setLastError(err);
        if (error) *error = err;
        lock.unlock();
        stop();
        return false;
    }
    return true;
}

void RemoteTransport::stop() {
    m_stopping.store(true, std::memory_order_release);
    wakeIoThread();
    if (m_thread.joinable()) m_thread.join();
    if (m_wakePipe[0] >= 0) {
        ::close(m_wakePipe[0]);
        m_wakePipe[0] = -1;
    }
    if (m_wakePipe[1] >= 0) {
        ::close(m_wakePipe[1]);
        m_wakePipe[1] = -1;
    }
    m_connected.store(false, std::memory_order_release);
    m_reconnecting.store(false, std::memory_order_release);
}

void RemoteTransport::reconnectNow() {
    m_reconnectNow.store(true, std::memory_order_release);
    wakeIoThread();
}

void RemoteTransport::wakeIoThread() {
    if (m_wakePipe[1] >= 0) {
        const char b = 1;
        [[maybe_unused]] const ssize_t ignored = ::write(m_wakePipe[1], &b, 1);
    }
}

void RemoteTransport::notifyInitialConnect(bool ok, const QString& err) {
    std::lock_guard<std::mutex> lock(m_initMu);
    if (m_initDone) return;
    m_initDone = true;
    m_initOk = ok;
    m_initError = err;
    m_initCv.notify_all();
}

void RemoteTransport::failAllPendingOpens(const QString& err) {
    QList<std::shared_ptr<PendingOpen>> pending;
    {
        std::lock_guard<std::mutex> lock(m_openMu);
        pending.swap(m_openQueue);
    }
    for (const auto& req : pending) {
        std::lock_guard<std::mutex> rl(req->mu);
        if (!req->done) {
            req->done = true;
            req->ok = false;
            req->error = err;
            if (req->peerFd >= 0) {
                ::close(req->peerFd);
                req->peerFd = -1;
            }
            req->cv.notify_all();
        }
    }
}

int RemoteTransport::openChannel(int timeoutMs, QString* error, const std::atomic<bool>* cancel) {
    if (m_stopping.load(std::memory_order_acquire) || !m_connected.load(std::memory_order_acquire)) {
        const QString err = lastError().isEmpty()
                                ? QStringLiteral("remote transport is not connected")
                                : lastError();
        if (error) *error = err;
        return -1;
    }
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        if (error) *error = QStringLiteral("cancelled");
        return -1;
    }

    int sv[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) != 0) {
        if (error) *error = QStringLiteral("socketpair failed: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        return -1;
    }

    auto req = std::make_shared<PendingOpen>();
    req->channelId = m_nextChannelId.fetch_add(1, std::memory_order_relaxed);
    if (req->channelId == 0) req->channelId = m_nextChannelId.fetch_add(1, std::memory_order_relaxed);
    req->peerFd = sv[1];

    {
        std::lock_guard<std::mutex> lock(m_openMu);
        m_openQueue.append(req);
    }
    wakeIoThread();

    QElapsedTimer timer;
    timer.start();
    std::unique_lock<std::mutex> rl(req->mu);
    while (!req->done) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            rl.unlock();
            ::close(sv[0]);
            if (error) *error = QStringLiteral("cancelled");
            return -1;
        }
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) {
            rl.unlock();
            ::close(sv[0]);
            if (error) *error = QStringLiteral("timed out opening remote channel");
            return -1;
        }
        const int slice = cancel ? std::min(remaining, 50) : remaining;
        req->cv.wait_for(rl, std::chrono::milliseconds(slice), [&] { return req->done; });
    }
    if (!req->ok) {
        const QString err = req->error.isEmpty() ? QStringLiteral("failed to open remote channel") : req->error;
        rl.unlock();
        ::close(sv[0]);
        if (error) *error = err;
        return -1;
    }
    return sv[0];
}

bool RemoteTransport::spawnChild(int& stdinFd, int& stdoutFd, int& stderrFd, pid_t& pid, QString& errOut) {
    int inPipe[2] = {-1, -1};
    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (::pipe2(inPipe, O_CLOEXEC) != 0 || ::pipe2(outPipe, O_CLOEXEC) != 0 || ::pipe2(errPipe, O_CLOEXEC) != 0) {
        errOut = QStringLiteral("pipe2 failed: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1], errPipe[0], errPipe[1]})
            if (fd >= 0) ::close(fd);
        return false;
    }

    QVector<QByteArray> storage;
    storage.reserve(m_argv.size());
    for (const QString& a : m_argv) storage.push_back(QFile::encodeName(a));
    QVector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (QByteArray& s : storage) argv.push_back(s.data());
    argv.push_back(nullptr);

    pid = ::fork();
    if (pid < 0) {
        errOut = QStringLiteral("fork failed: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1], errPipe[0], errPipe[1]}) ::close(fd);
        return false;
    }
    if (pid == 0) {
        ::dup2(inPipe[0], STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(errPipe[1], STDERR_FILENO);
        for (int fd : {inPipe[0], inPipe[1], outPipe[0], outPipe[1], errPipe[0], errPipe[1]}) ::close(fd);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }

    ::close(inPipe[0]);
    ::close(outPipe[1]);
    ::close(errPipe[1]);
    stdinFd = inPipe[1];
    stdoutFd = outPipe[0];
    stderrFd = errPipe[0];
    setNonBlocking(stdinFd);
    setNonBlocking(stdoutFd);
    setNonBlocking(stderrFd);
    m_childPid.store(pid, std::memory_order_release);
    return true;
}

void RemoteTransport::reapChild(pid_t& pid, int& stdinFd, int& stdoutFd, int& stderrFd) {
    if (stdinFd >= 0) {
        ::close(stdinFd);
        stdinFd = -1;
    }
    if (stdoutFd >= 0) {
        ::close(stdoutFd);
        stdoutFd = -1;
    }
    if (stderrFd >= 0) {
        ::close(stderrFd);
        stderrFd = -1;
    }
    if (pid > 0) {
        ::kill(pid, SIGTERM);
        QElapsedTimer deadline;
        deadline.start();
        int status = 0;
        while (deadline.elapsed() < 500) {
            const pid_t r = ::waitpid(pid, &status, WNOHANG);
            if (r == pid || r < 0) {
                pid = -1;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        if (pid > 0) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            pid = -1;
        }
    }
    m_childPid.store(-1, std::memory_order_release);
}

void RemoteTransport::runLoop() {
    int attempt = 0;
    int backoffMs = m_backoffInitialMs.load(std::memory_order_acquire);
    bool everConnected = false;

    while (!m_stopping.load(std::memory_order_acquire)) {
        int childIn = -1;
        int childOut = -1;
        int childErr = -1;
        pid_t childPid = -1;
        QString spawnErr;

        if (!spawnChild(childIn, childOut, childErr, childPid, spawnErr)) {
            setLastError(spawnErr);
            if (!everConnected) {
                notifyInitialConnect(false, spawnErr);
                return;
            }
        } else {
            QByteArray pipeInBuf;
            QByteArray pipeOutBuf;
            qsizetype pipeOutOffset = 0;
            QByteArray stderrBuf;
            std::unordered_map<uint32_t, Channel> channels;
            QVector<uint32_t> channelOrder;
            std::unordered_map<uint32_t, std::shared_ptr<PendingOpen>> inflightOpens;
            int rrCursor = 0;

            auto queueToChild = [&](const QByteArray& bytes) {
                if (pipeOutOffset > 0 && pipeOutOffset == pipeOutBuf.size()) {
                    pipeOutBuf.clear();
                    pipeOutOffset = 0;
                } else if (pipeOutOffset > 65536) {
                    pipeOutBuf.remove(0, pipeOutOffset);
                    pipeOutOffset = 0;
                }
                pipeOutBuf.append(bytes);
            };

            auto closeChannel = [&](uint32_t cid, bool notifyRemote) {
                auto it = channels.find(cid);
                if (it == channels.end()) return;
                if (it->second.fd >= 0) ::close(it->second.fd);
                channels.erase(it);
                channelOrder.removeOne(cid);
                if (notifyRemote) queueToChild(cortlandd::encodeMux(cid, cortlandd::MuxOp::Close));
            };

            // Send an initial Ping immediately to verify the bridge is alive.
            QElapsedTimer pingTimer;
            pingTimer.start();
            QElapsedTimer lastPongTimer;
            lastPongTimer.start();
            bool handshakeVerified = false;
            uint64_t pingSeq = 1;
            {
                QByteArray p(8, Qt::Uninitialized);
                qToBigEndian<quint64>(pingSeq++, reinterpret_cast<uchar*>(p.data()));
                queueToChild(cortlandd::encodeMux(0, cortlandd::MuxOp::Ping, p));
            }

            bool alive = true;
            QString disconnectReason;
            bool inboundPaused = false;
            QElapsedTimer lastChannelDrain;
            lastChannelDrain.start();

            while (alive && !m_stopping.load(std::memory_order_acquire)) {
                qsizetype maxChannelPending = 0;
                for (const auto& [cid, ch] : channels) {
                    maxChannelPending = std::max(maxChannelPending, ch.outbox.size() - ch.outboxOffset);
                }
                if (!inboundPaused && maxChannelPending >= kChannelHighWater) inboundPaused = true;
                else if (inboundPaused && maxChannelPending <= kChannelLowWater) inboundPaused = false;
                // While paused nothing is read from the link, so it can't be
                // judged: the liveness clock starts over once reading resumes.
                if (inboundPaused) {
                    lastPongTimer.restart();
                    if (lastChannelDrain.elapsed() >= kStalledChannelMs) {
                        QVector<uint32_t> stalled;
                        for (const auto& [cid, ch] : channels) {
                            if (ch.outbox.size() - ch.outboxOffset >= kChannelHighWater) stalled.push_back(cid);
                        }
                        for (uint32_t cid : stalled) closeChannel(cid, true);
                        inboundPaused = false;
                    }
                } else {
                    lastChannelDrain.restart();
                }

                // Drain newly queued openChannel() requests.
                QList<std::shared_ptr<PendingOpen>> newOpens;
                {
                    std::lock_guard<std::mutex> lock(m_openMu);
                    newOpens.swap(m_openQueue);
                }
                for (const auto& req : newOpens) {
                    if (!handshakeVerified) {
                        std::lock_guard<std::mutex> rl(req->mu);
                        req->done = true;
                        req->ok = false;
                        req->error = QStringLiteral("remote transport is not ready");
                        if (req->peerFd >= 0) {
                            ::close(req->peerFd);
                            req->peerFd = -1;
                        }
                        req->cv.notify_all();
                        continue;
                    }
                    inflightOpens.emplace(req->channelId, req);
                    queueToChild(cortlandd::encodeMux(req->channelId, cortlandd::MuxOp::Open));
                }

                // Periodic keepalive ping / stall detection.
                const int pingInterval = m_pingIntervalMs.load(std::memory_order_acquire);
                const int pingTimeout = m_pingTimeoutMs.load(std::memory_order_acquire);
                if (handshakeVerified && pingTimer.elapsed() >= pingInterval) {
                    pingTimer.restart();
                    QByteArray p(8, Qt::Uninitialized);
                    qToBigEndian<quint64>(pingSeq++, reinterpret_cast<uchar*>(p.data()));
                    queueToChild(cortlandd::encodeMux(0, cortlandd::MuxOp::Ping, p));
                }
                if (handshakeVerified && lastPongTimer.elapsed() >= pingInterval + pingTimeout) {
                    disconnectReason = QStringLiteral("Connection to %1 timed out").arg(hostName());
                    alive = false;
                    break;
                }

                const qsizetype pipePending = pipeOutBuf.size() - pipeOutOffset;
                const bool throttleChannelReads = pipePending >= kMaxPipeBacklog;

                QVector<pollfd> pfds;
                pfds.reserve(4 + channelOrder.size());
                pfds.push_back(pollfd{m_wakePipe[0], POLLIN, 0});
                pfds.push_back(pollfd{childOut, short(inboundPaused ? 0 : POLLIN), 0});
                pfds.push_back(pollfd{childIn, short(pipePending > 0 ? POLLOUT : 0), 0});
                pfds.push_back(pollfd{childErr, POLLIN, 0});

                const int nCh = channelOrder.size();
                const int startIdx = nCh > 0 ? (rrCursor % nCh) : 0;
                QVector<uint32_t> polledChannels;
                polledChannels.reserve(nCh);
                for (int i = 0; i < nCh; ++i) {
                    const uint32_t cid = channelOrder[(startIdx + i) % nCh];
                    const Channel& ch = channels[cid];
                    short ev = 0;
                    if (!throttleChannelReads) ev |= POLLIN;
                    if (ch.outbox.size() > ch.outboxOffset) ev |= POLLOUT;
                    pfds.push_back(pollfd{ch.fd, ev, 0});
                    polledChannels.push_back(cid);
                }

                const int prc = ::poll(pfds.data(), nfds_t(pfds.size()), 100);
                if (prc < 0) {
                    if (errno == EINTR) continue;
                    disconnectReason = QStringLiteral("poll failed");
                    break;
                }
                if (prc == 0) continue;

                // Wake pipe
                if (pfds[0].revents & POLLIN) {
                    char tmp[64];
                    while (::read(m_wakePipe[0], tmp, sizeof(tmp)) > 0) {}
                }

                // Child stderr (capture SSH errors like "Permission denied" or "command not found")
                if (pfds[3].revents & (POLLIN | POLLHUP)) {
                    char ebuf[4096];
                    while (true) {
                        const ssize_t n = ::read(childErr, ebuf, sizeof(ebuf));
                        if (n > 0) {
                            if (stderrBuf.size() < 16384) stderrBuf.append(ebuf, n);
                            continue;
                        }
                        break;
                    }
                }

                // Write to child stdin
                if (pfds[2].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    alive = false;
                    break;
                }
                if ((pfds[2].revents & POLLOUT) && pipeOutBuf.size() > pipeOutOffset) {
                    while (pipeOutBuf.size() > pipeOutOffset) {
                        const ssize_t n = ::write(childIn, pipeOutBuf.constData() + pipeOutOffset,
                                                  size_t(pipeOutBuf.size() - pipeOutOffset));
                        if (n > 0) {
                            pipeOutOffset += n;
                            continue;
                        }
                        if (n < 0 && errno == EINTR) continue;
                        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                        alive = false;
                        break;
                    }
                    if (pipeOutOffset == pipeOutBuf.size()) {
                        pipeOutBuf.clear();
                        pipeOutOffset = 0;
                    }
                }
                if (!alive) break;

                // Read mux packets from child stdout
                if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
                    char buf[65536];
                    qsizetype readThisPass = 0;
                    while (readThisPass < kMaxBridgeRead) {
                        const ssize_t n = ::read(childOut, buf, sizeof(buf));
                        if (n > 0) {
                            readThisPass += n;
                            pipeInBuf.append(buf, n);
                            // Any bytes from the bridge show the link is alive:
                            // on a slow link a Pong can wait behind bulk data.
                            lastPongTimer.restart();
                            continue;
                        }
                        if (n < 0 && errno == EINTR) continue;
                        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                        alive = false;
                        break;
                    }
                    while (alive) {
                        cortlandd::MuxPacket pkt;
                        const cortlandd::MuxDecodeResult res = cortlandd::decodeMux(pipeInBuf, pkt);
                        if (res == cortlandd::MuxDecodeResult::NeedMore) break;
                        if (res == cortlandd::MuxDecodeResult::Invalid) {
                            disconnectReason = QStringLiteral("Malformed bridge stream from %1").arg(hostName());
                            alive = false;
                            break;
                        }
                        switch (pkt.op) {
                        case cortlandd::MuxOp::Pong:
                            lastPongTimer.restart();
                            if (!handshakeVerified) {
                                handshakeVerified = true;
                                everConnected = true;
                                attempt = 0;
                                backoffMs = m_backoffInitialMs.load(std::memory_order_acquire);
                                m_connected.store(true, std::memory_order_release);
                                m_reconnecting.store(false, std::memory_order_release);
                                setLastError({});
                                notifyInitialConnect(true, {});
                                QMetaObject::invokeMethod(
                                    this,
                                    [this] {
                                        emit connectedChanged();
                                        emit connected();
                                    },
                                    Qt::QueuedConnection);
                            }
                            break;
                        case cortlandd::MuxOp::Ping:
                            queueToChild(cortlandd::encodeMux(0, cortlandd::MuxOp::Pong, pkt.payload));
                            break;
                        case cortlandd::MuxOp::Notice: {
                            const QString msg = QString::fromUtf8(pkt.payload).trimmed();
                            if (!msg.isEmpty()) {
                                bool emitNow = false;
                                {
                                    std::lock_guard<std::mutex> lock(m_stateMu);
                                    if (!m_noticeEmitted) {
                                        m_notice = msg;
                                        m_noticeEmitted = true;
                                        emitNow = true;
                                    }
                                }
                                if (emitNow) {
                                    QMetaObject::invokeMethod(
                                        this, [this, msg] { emit noticeReceived(msg); }, Qt::QueuedConnection);
                                }
                            }
                            break;
                        }
                        case cortlandd::MuxOp::OpenAck: {
                            auto it = inflightOpens.find(pkt.channel);
                            if (it == inflightOpens.end()) break;
                            auto req = it->second;
                            inflightOpens.erase(it);
                            bool ok = false;
                            QString err;
                            if (!cortlandd::decodeMuxOpenAck(pkt.payload, ok, err)) {
                                ok = false;
                                err = QStringLiteral("malformed OpenAck");
                            }
                            std::lock_guard<std::mutex> rl(req->mu);
                            if (ok && req->peerFd >= 0) {
                                channels.emplace(pkt.channel, Channel{pkt.channel, req->peerFd, {}, 0});
                                channelOrder.push_back(pkt.channel);
                                req->peerFd = -1;
                                req->ok = true;
                            } else {
                                if (req->peerFd >= 0) {
                                    ::close(req->peerFd);
                                    req->peerFd = -1;
                                }
                                req->ok = false;
                                req->error = err;
                            }
                            req->done = true;
                            req->cv.notify_all();
                            break;
                        }
                        case cortlandd::MuxOp::Data: {
                            auto it = channels.find(pkt.channel);
                            if (it == channels.end()) break;
                            Channel& ch = it->second;
                            const qsizetype pending = ch.outbox.size() - ch.outboxOffset;
                            if (pending + pkt.payload.size() > kMaxChannelOutbox) {
                                closeChannel(pkt.channel, true);
                                break;
                            }
                            if (ch.outboxOffset > 0 && ch.outboxOffset == ch.outbox.size()) {
                                ch.outbox.clear();
                                ch.outboxOffset = 0;
                            }
                            ch.outbox.append(pkt.payload);
                            break;
                        }
                        case cortlandd::MuxOp::Close:
                            closeChannel(pkt.channel, false);
                            break;
                        case cortlandd::MuxOp::Open:
                            break;
                        }
                    }
                }
                if (!alive) break;

                // Pump local socketpair channels
                QVector<uint32_t> toClose;
                for (int i = 0; i < polledChannels.size(); ++i) {
                    const uint32_t cid = polledChannels[i];
                    auto it = channels.find(cid);
                    if (it == channels.end()) continue;
                    Channel& ch = it->second;
                    const short rev = pfds[4 + i].revents;

                    if ((rev & POLLOUT) && ch.outbox.size() > ch.outboxOffset) {
                        while (ch.outbox.size() > ch.outboxOffset) {
                            const ssize_t n = ::send(ch.fd, ch.outbox.constData() + ch.outboxOffset,
                                                     size_t(ch.outbox.size() - ch.outboxOffset), MSG_NOSIGNAL);
                            if (n > 0) {
                                ch.outboxOffset += n;
                                lastChannelDrain.restart();
                                continue;
                            }
                            if (n < 0 && errno == EINTR) continue;
                            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                            toClose.push_back(cid);
                            break;
                        }
                        if (ch.outboxOffset == ch.outbox.size()) {
                            ch.outbox.clear();
                            ch.outboxOffset = 0;
                        }
                    }
                    if (toClose.contains(cid)) continue;

                    if (rev & (POLLIN | POLLHUP | POLLERR)) {
                        char buf[cortlandd::kMuxChunkSize];
                        const ssize_t n = ::recv(ch.fd, buf, sizeof(buf), 0);
                        if (n > 0) {
                            queueToChild(cortlandd::encodeMux(cid, cortlandd::MuxOp::Data, buf, n));
                        } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                            toClose.push_back(cid);
                        }
                    }
                }
                for (uint32_t cid : toClose) closeChannel(cid, true);
                if (!channelOrder.isEmpty()) rrCursor = (rrCursor + 1) % channelOrder.size();

                // Opportunistically flush writes to child stdin immediately.
                while (alive && pipeOutBuf.size() > pipeOutOffset) {
                    const ssize_t n = ::write(childIn, pipeOutBuf.constData() + pipeOutOffset,
                                              size_t(pipeOutBuf.size() - pipeOutOffset));
                    if (n > 0) {
                        pipeOutOffset += n;
                        continue;
                    }
                    if (n < 0 && errno == EINTR) continue;
                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                    alive = false;
                    break;
                }
                if (pipeOutOffset == pipeOutBuf.size()) {
                    pipeOutBuf.clear();
                    pipeOutOffset = 0;
                }
            }

            // Drain any remaining stderr for a helpful error message.
            if (childErr >= 0) {
                char ebuf[4096];
                while (stderrBuf.size() < 16384) {
                    const ssize_t n = ::read(childErr, ebuf, sizeof(ebuf));
                    if (n <= 0) break;
                    stderrBuf.append(ebuf, n);
                }
            }

            // Close all channels so DaemonPty / DaemonControlClient see EOF immediately.
            for (auto& kv : channels) {
                if (kv.second.fd >= 0) ::close(kv.second.fd);
            }
            channels.clear();
            channelOrder.clear();

            const QString stderrText = QString::fromUtf8(stderrBuf).trimmed();
            if (disconnectReason.isEmpty()) {
                if (!stderrText.isEmpty()) {
                    if (stderrText.contains(QStringLiteral("command not found"), Qt::CaseInsensitive) ||
                        stderrText.contains(QStringLiteral("No such file or directory"), Qt::CaseInsensitive)) {
                        disconnectReason =
                            QStringLiteral(
                                "cortlandd not found on %1. Install Cortland (or cortlandd) on %1 and ensure it is on "
                                "PATH (or set remote_bin in config.toml). (%2)")
                                .arg(hostName(), stderrText);
                    } else {
                        disconnectReason = stderrText;
                    }
                } else {
                    disconnectReason = QStringLiteral("Disconnected from %1").arg(hostName());
                }
            }

            for (auto& kv : inflightOpens) {
                auto& req = kv.second;
                std::lock_guard<std::mutex> rl(req->mu);
                req->done = true;
                req->ok = false;
                req->error = disconnectReason;
                if (req->peerFd >= 0) {
                    ::close(req->peerFd);
                    req->peerFd = -1;
                }
                req->cv.notify_all();
            }
            inflightOpens.clear();
            failAllPendingOpens(disconnectReason);

            reapChild(childPid, childIn, childOut, childErr);

            const bool wasConnected = m_connected.exchange(false, std::memory_order_acq_rel);
            setLastError(disconnectReason);

            if (!everConnected) {
                notifyInitialConnect(false, disconnectReason);
                return;
            }
            if (wasConnected && !m_stopping.load(std::memory_order_acquire)) {
                m_reconnecting.store(m_reconnectEnabled.load(std::memory_order_acquire), std::memory_order_release);
                QMetaObject::invokeMethod(
                    this,
                    [this, disconnectReason] {
                        emit connectedChanged();
                        emit disconnected(disconnectReason);
                    },
                    Qt::QueuedConnection);
            }
        }

        if (m_stopping.load(std::memory_order_acquire) || !m_reconnectEnabled.load(std::memory_order_acquire)) break;

        ++attempt;
        const int delay = backoffMs;
        backoffMs = std::min(30000, backoffMs * 2);
        m_reconnecting.store(true, std::memory_order_release);
        QMetaObject::invokeMethod(
            this,
            [this, attempt, delay] {
                emit connectedChanged();
                emit reconnecting(attempt, delay);
            },
            Qt::QueuedConnection);

        // Sleep for `delay` ms, interruptible immediately by reconnectNow() or stop().
        QElapsedTimer waitTimer;
        waitTimer.start();
        while (!m_stopping.load(std::memory_order_acquire) && waitTimer.elapsed() < delay) {
            if (m_reconnectNow.exchange(false, std::memory_order_acq_rel)) {
                backoffMs = m_backoffInitialMs.load(std::memory_order_acquire);
                break;
            }
            const int rem = std::max(1, delay - int(waitTimer.elapsed()));
            pollfd p{m_wakePipe[0], POLLIN, 0};
            if (::poll(&p, 1, std::min(rem, 200)) > 0 && (p.revents & POLLIN)) {
                char tmp[64];
                while (::read(m_wakePipe[0], tmp, sizeof(tmp)) > 0) {}
            }
        }
        m_reconnectNow.store(false, std::memory_order_release);
    }

    failAllPendingOpens(QStringLiteral("remote transport stopped"));
    notifyInitialConnect(false, QStringLiteral("remote transport stopped"));
}

RemoteHelper::RemoteHelper(RemoteTransport* transport, Config* config, QObject* parent)
    : QObject(parent), m_config(config) {
    setTransport(transport);
}

void RemoteHelper::setRemoteMode(const RemoteHostSpec& spec, bool isManaged) {
    m_spec = spec;
    m_isRemote = true;
    m_isManaged = isManaged;
    emit stateChanged();
}

void RemoteHelper::setTransport(RemoteTransport* transport) {
    if (m_transport) disconnect(m_transport, nullptr, this, nullptr);
    m_transport = transport;
    if (m_transport) {
        m_isRemote = true;
        if (m_spec.host.isEmpty()) m_spec = m_transport->spec();
        connect(m_transport, &RemoteTransport::connectedChanged, this, &RemoteHelper::stateChanged);
        connect(m_transport, &RemoteTransport::errorChanged, this, &RemoteHelper::stateChanged);
        connect(m_transport, &RemoteTransport::noticeReceived, this, &RemoteHelper::noticeChanged);
    }
    emit stateChanged();
}

void RemoteHelper::setExtraNotice(const QString& msg) {
    m_extraNotice = msg;
    if (!msg.isEmpty()) emit noticeChanged(msg);
}

void RemoteHelper::setFsSupported(bool on) {
    if (m_fsSupported == on) return;
    m_fsSupported = on;
    emit stateChanged();
}

void RemoteHelper::setPendingConsent(ConsentInfo info, ConnectCallback onConnect) {
    m_spec = info.spec;
    m_isRemote = true;
    m_isManaged = true;
    m_consent = std::move(info);
    m_connectCallback = std::move(onConnect);
    m_pendingConsent = true;
    m_consentBusy = false;
    m_consentProgress.clear();
    m_consentError.clear();
    emit consentChanged();
    emit stateChanged();
}

QString RemoteHelper::hostName() const {
    if (m_transport) return m_transport->hostName();
    return m_spec.name.isEmpty() ? m_spec.host : m_spec.name;
}

QString RemoteHelper::notice() const {
    const QString tNotice = m_transport ? m_transport->notice() : QString();
    if (!tNotice.isEmpty()) return tNotice;
    return m_extraNotice;
}

bool RemoteHelper::alwaysUpdate() const {
    if (!m_config) return false;
    return m_config->remoteHostAlwaysUpdate(hostName());
}

void RemoteHelper::setAlwaysUpdate(bool on) {
    if (!m_config || hostName().isEmpty()) return;
    m_config->setRemoteHostAlwaysUpdate(hostName(), on);
    emit stateChanged();
}

void RemoteHelper::reconnectNow() {
    if (m_transport) m_transport->reconnectNow();
}

QVariantList RemoteHelper::availableHosts() const {
    return RemoteTransport::listAvailableHosts(m_config ? m_config->remoteHosts() : QVariantList{});
}

bool RemoteHelper::openRemoteWindow(const QString& target) const {
    const QString trimmed = target.trimmed();
    if (trimmed.isEmpty()) return false;
    const QString appBin = QCoreApplication::applicationFilePath();
    if (appBin.isEmpty()) return false;
    return QProcess::startDetached(appBin, {QStringLiteral("--remote"), trimmed});
}

void RemoteHelper::confirmInstallOrUpdate(bool alwaysUpdateChecked) {
    if (!m_pendingConsent || m_consentBusy) return;
    if (m_consent.mode == QLatin1String("update") && alwaysUpdateChecked && m_config) {
        m_config->setRemoteHostAlwaysUpdate(hostName(), true);
        emit stateChanged();
    }
    m_consentBusy = true;
    m_consentError.clear();
    m_consentProgress = (m_consent.mode == QLatin1String("update") || m_consent.mode == QLatin1String("auto_update"))
                            ? QStringLiteral("Preparing update…")
                            : QStringLiteral("Preparing install…");
    emit consentChanged();

    const RemoteHostSpec spec = m_consent.spec;
    const bool isUpdate = (m_consent.mode == QLatin1String("update") || m_consent.mode == QLatin1String("auto_update"));
    const QString prevVer = m_consent.remoteVersion;
    RemoteInstaller::ResolvedTarball tb;
    tb.ok = m_consent.tarballOk;
    tb.official = m_consent.tarballOfficial;
    tb.error = m_consent.tarballError;
    tb.arch = m_consent.tarballArch;
    tb.version = m_consent.tarballVersion;
    tb.buildId = m_consent.tarballBuildId;
    tb.fileName = m_consent.tarballFile;
    tb.pinnedSha256 = m_consent.tarballSha256;
    tb.localPath = m_consent.tarballLocalPath;
    tb.downloadUrl = m_consent.tarballDownloadUrl;
    tb.sourceDisplay = m_consent.tarballSource;
    tb.remoteInstallDir = m_consent.tarballRemotePath;
    tb.downloadBytes = m_consent.tarballDownloadBytes;
    tb.unpackedBytes = m_consent.tarballUnpackedBytes;

    const QString bundleDir = m_config ? m_config->remoteBundleDir() : QString();
    const QString releaseUrl = m_config ? m_config->remoteReleaseUrl() : QString();

    (void)QtConcurrent::run([this, spec, tb, isUpdate, prevVer, bundleDir, releaseUrl] {
        RemoteInstaller installer;
        if (!bundleDir.isEmpty()) installer.setBundleDirOverride(bundleDir);
        if (!releaseUrl.isEmpty()) installer.setReleaseUrlOverride(releaseUrl);
        const RemoteInstaller::ActionResult res = installer.installOrUpdate(
            spec, tb, isUpdate, prevVer,
            [this](const QString&, const QString& detail) {
                QMetaObject::invokeMethod(
                    this,
                    [this, detail] {
                        m_consentProgress = detail;
                        emit consentChanged();
                    },
                    Qt::QueuedConnection);
            },
            cortlandd::buildId());
        QMetaObject::invokeMethod(
            this,
            [this, spec, res] {
                if (!res.ok) {
                    m_consentBusy = false;
                    m_consentError = res.error;
                    m_consentProgress.clear();
                    emit consentChanged();
                    return;
                }
                RemoteHostSpec connectSpec = spec;
                connectSpec.remoteBin = res.remoteBin;
                QString connErr;
                const bool ok = m_connectCallback && m_connectCallback(connectSpec, &connErr);
                m_consentBusy = false;
                if (!ok) {
                    m_consentError = connErr.isEmpty() ? QStringLiteral("Failed to connect after install") : connErr;
                    m_consentProgress.clear();
                    emit consentChanged();
                    return;
                }
                m_pendingConsent = false;
                m_consentProgress.clear();
                m_consentError.clear();
                emit consentChanged();
                emit stateChanged();
                emit readyToConnect();
            },
            Qt::QueuedConnection);
    });
}

void RemoteHelper::skipUpdateAndConnect() {
    if (!m_pendingConsent || m_consentBusy) return;
    RemoteHostSpec connectSpec = m_consent.spec;
    connectSpec.remoteBin = m_consent.existingRemoteBin;
    QString connErr;
    const bool ok = m_connectCallback && m_connectCallback(connectSpec, &connErr);
    if (!ok) {
        m_consentError = connErr.isEmpty() ? QStringLiteral("Failed to connect to remote host") : connErr;
        emit consentChanged();
        return;
    }
    m_pendingConsent = false;
    m_consentError.clear();
    emit consentChanged();
    emit stateChanged();
    emit readyToConnect();
}

bool RemoteHelper::connectWithoutDaemon() {
    QString err;
    const QStringList cmd = RemoteInstaller::plainSshCommand(m_spec.host, &err);
    if (cmd.isEmpty()) {
        m_consentError = err;
        emit consentChanged();
        return false;
    }
    // Open a plain ssh session as a tab in the LOCAL Cortland window (like the
    // SSH hosts panel), never a remote window, leaving the host untouched.
    const QString localSock = qEnvironmentVariableIsSet("CORTLAND_SOCKET_PATH")
                                  ? qEnvironmentVariable("CORTLAND_SOCKET_PATH")
                                  : (QDir::homePath() + QStringLiteral("/.config/cortland/cortland.sock"));
    const QString sshLine = cmd.join(QLatin1Char(' '));
    singleinstance::InstanceLock dummy;
    const auto fwd = singleinstance::acquireOrForward(localSock, {}, sshLine, dummy);
    if (fwd == singleinstance::Result::Forwarded) {
        return true;
    }
    // No local Cortland window running yet: launch one with `-e ssh -- <host>`.
    dummy.release();
    const QString appBin = QCoreApplication::applicationFilePath();
    if (appBin.isEmpty()) return false;
    QStringList args{QStringLiteral("-e")};
    args << cmd;
    return QProcess::startDetached(appBin, args);
}

void RemoteHelper::requestUninstall(const QString& target) {
    if (m_uninstallBusy) return;
    const QString host = target.trimmed().isEmpty() ? hostName() : target.trimmed();
    if (host.isEmpty()) return;
    const RemoteHostSpec spec =
        RemoteTransport::resolveHost(host, m_config ? m_config->remoteHosts() : QVariantList{});
    m_uninstallHost = host;
    m_uninstallActiveSessions = 0;
    m_uninstallNeedsConfirm = false;
    m_uninstallBusy = true;
    m_uninstallMessage = QStringLiteral("Checking cortlandd on %1…").arg(host);
    m_uninstallError.clear();
    emit uninstallChanged();

    (void)QtConcurrent::run([this, spec, host] {
        RemoteInstaller installer;
        const RemoteInstaller::ActionResult res = installer.uninstall(spec, /*forceStopSessions=*/false);
        QMetaObject::invokeMethod(
            this,
            [this, host, res] {
                m_uninstallBusy = false;
                if (res.needsConfirmation) {
                    m_uninstallNeedsConfirm = true;
                    m_uninstallActiveSessions = res.activeSessions;
                    m_uninstallMessage = res.message;
                    m_uninstallError.clear();
                    emit uninstallChanged();
                    return;
                }
                if (!res.ok) {
                    m_uninstallNeedsConfirm = false;
                    m_uninstallMessage.clear();
                    m_uninstallError = res.error;
                    emit uninstallChanged();
                    return;
                }
                m_uninstallNeedsConfirm = false;
                m_uninstallMessage = res.message;
                m_uninstallError.clear();
                const bool wasCurrent = isRemote() && (host == hostName() || host == m_spec.host);
                if (wasCurrent && m_transport) {
                    m_transport->setReconnectEnabled(false);
                    m_transport->stop();
                }
                emit uninstallChanged();
                emit uninstallFinished(host, wasCurrent);
            },
            Qt::QueuedConnection);
    });
}

void RemoteHelper::confirmUninstall() {
    if (m_uninstallBusy || m_uninstallHost.isEmpty()) return;
    const QString host = m_uninstallHost;
    const RemoteHostSpec spec =
        RemoteTransport::resolveHost(host, m_config ? m_config->remoteHosts() : QVariantList{});
    m_uninstallBusy = true;
    m_uninstallNeedsConfirm = false;
    m_uninstallMessage = QStringLiteral("Removing cortlandd from %1…").arg(host);
    m_uninstallError.clear();
    emit uninstallChanged();

    (void)QtConcurrent::run([this, spec, host] {
        RemoteInstaller installer;
        const RemoteInstaller::ActionResult res = installer.uninstall(spec, /*forceStopSessions=*/true);
        QMetaObject::invokeMethod(
            this,
            [this, host, res] {
                m_uninstallBusy = false;
                if (!res.ok) {
                    m_uninstallMessage.clear();
                    m_uninstallError = res.error;
                    emit uninstallChanged();
                    return;
                }
                m_uninstallMessage = res.message;
                m_uninstallError.clear();
                const bool wasCurrent = isRemote() && (host == hostName() || host == m_spec.host);
                if (wasCurrent && m_transport) {
                    m_transport->setReconnectEnabled(false);
                    m_transport->stop();
                }
                emit uninstallChanged();
                emit uninstallFinished(host, wasCurrent);
            },
            Qt::QueuedConnection);
    });
}

void RemoteHelper::clearUninstallState() {
    m_uninstallHost.clear();
    m_uninstallActiveSessions = 0;
    m_uninstallNeedsConfirm = false;
    m_uninstallBusy = false;
    m_uninstallMessage.clear();
    m_uninstallError.clear();
    emit uninstallChanged();
}
