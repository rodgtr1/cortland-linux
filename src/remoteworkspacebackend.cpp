#include "remoteworkspacebackend.h"

#include "daemonprotocol.h"
#include "remotetransport.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMetaObject>
#include <QSet>
#include <QThread>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

QString watchKindToString(workspace::WatchKind kind) {
    switch (kind) {
    case workspace::WatchKind::Dir: return QStringLiteral("dir");
    case workspace::WatchKind::File: return QStringLiteral("file");
    case workspace::WatchKind::GitStatus: return QStringLiteral("git_status");
    case workspace::WatchKind::GitBranch: return QStringLiteral("git_branch");
    }
    return QStringLiteral("dir");
}

QByteArray encodeWatchAdd(quint64 watchId, workspace::WatchKind kind, const QString& root, const QStringList& paths) {
    QJsonArray arr;
    for (const QString& p : paths) arr.append(p);
    return cortlandd::encodeJsonFrame(cortlandd::FrameType::FsWatch, {
        {QStringLiteral("watchId"), qint64(watchId)},
        {QStringLiteral("action"), QStringLiteral("add")},
        {QStringLiteral("kind"), watchKindToString(kind)},
        {QStringLiteral("root"), root},
        {QStringLiteral("paths"), arr},
    });
}

}  // namespace

RemoteWorkspaceBackend::RemoteWorkspaceBackend(RemoteTransport* transport, bool supported, QObject* parent)
    : WorkspaceBackend(parent), m_transport(transport), m_supported(supported) {
    if (::pipe(m_wakePipe) == 0) {
        ::fcntl(m_wakePipe[0], F_SETFD, FD_CLOEXEC);
        ::fcntl(m_wakePipe[1], F_SETFD, FD_CLOEXEC);
        ::fcntl(m_wakePipe[0], F_SETFL, O_NONBLOCK);
        ::fcntl(m_wakePipe[1], F_SETFL, O_NONBLOCK);
    }

    if (m_transport) {
        connect(m_transport, &RemoteTransport::disconnected, this, [this](const QString&) {
            m_forceCloseChannel.store(true, std::memory_order_release);
            failAllPending(QStringLiteral("disconnected"), disconnectedMessage());
            wakeIoThread();
            emit connectionChanged();
        });
        connect(m_transport, &RemoteTransport::connected, this, [this]() {
            if (m_paused.load(std::memory_order_acquire)) return;
            m_forceCloseChannel.store(false, std::memory_order_release);
            if (m_gitMissing.exchange(false, std::memory_order_acq_rel)) {
                emit gitMissingChanged();
            }
            wakeIoThread();
            emit connectionChanged();
            if (m_everConnected.exchange(true, std::memory_order_acq_rel)) {
                emit reconnected();
            }
        });
        if (m_transport->isConnected()) m_everConnected.store(true, std::memory_order_release);
    }

    m_thread = std::thread([this]() { runLoop(); });
}

RemoteWorkspaceBackend::~RemoteWorkspaceBackend() { stop(); }

void RemoteWorkspaceBackend::stop() {
    if (m_stopping.exchange(true, std::memory_order_acq_rel)) return;
    failAllPending(QStringLiteral("disconnected"), disconnectedMessage());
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
}

void RemoteWorkspaceBackend::setSupported(bool supported) {
    const bool prev = m_supported.exchange(supported, std::memory_order_acq_rel);
    if (prev != supported) {
        if (!supported) {
            failAllPending(QStringLiteral("unsupported"),
                           QStringLiteral("Update cortlandd on %1 to browse remote files.").arg(hostName()));
        }
        wakeIoThread();
        emit connectionChanged();
    }
}

void RemoteWorkspaceBackend::setPaused(bool paused) {
    const bool prev = m_paused.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) return;
    if (paused) {
        m_forceCloseChannel.store(true, std::memory_order_release);
        failAllPending(QStringLiteral("disconnected"),
                       QStringLiteral("Sessions moved to another window. Take back control to continue."));
    } else {
        m_forceCloseChannel.store(false, std::memory_order_release);
    }
    wakeIoThread();
    emit connectionChanged();
    if (!paused && isConnected()) {
        emit reconnected();
    }
}

void RemoteWorkspaceBackend::setGitMissing(bool missing) {
    if (m_gitMissing.exchange(missing, std::memory_order_acq_rel) != missing) {
        emit gitMissingChanged();
    }
}

void RemoteWorkspaceBackend::recheckToolsAsync() {
    if (!isSupported() || !isConnected() || m_stopping.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_toolsCheckReqId != 0) return;
        const quint64 id = m_nextReqId.fetch_add(1, std::memory_order_relaxed);
        m_toolsCheckReqId = id;
        m_outQueue.append(cortlandd::encodeJsonFrame(cortlandd::FrameType::FsRequest, {
            {QStringLiteral("id"), qint64(id)},
            {QStringLiteral("op"), QStringLiteral("tools")},
        }));
    }
    wakeIoThread();
}

void RemoteWorkspaceBackend::applyCapabilities(const QStringList& capabilities, const QJsonObject& tools) {
    const bool fsSup = capabilities.contains(QStringLiteral("fs"));
    setSupported(fsSup);
    bool gitAvail = true;
    if (tools.contains(QStringLiteral("git"))) {
        gitAvail = tools.value(QStringLiteral("git")).toBool(true);
    } else if (fsSup) {
        gitAvail = capabilities.contains(QStringLiteral("git"));
    }
    setGitMissing(fsSup && !gitAvail);
}

bool RemoteWorkspaceBackend::isConnected() const {
    return !m_paused.load(std::memory_order_acquire) && m_transport && m_transport->isConnected();
}

QString RemoteWorkspaceBackend::hostName() const {
    return m_transport ? m_transport->hostName() : QString();
}

void RemoteWorkspaceBackend::wakeIoThread() {
    if (m_wakePipe[1] >= 0) {
        const char b = 'W';
        const ssize_t r = ::write(m_wakePipe[1], &b, 1);
        Q_UNUSED(r);
    }
}

void RemoteWorkspaceBackend::enqueueFrame(const QByteArray& encoded) {
    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_outQueue.append(encoded);
    }
    wakeIoThread();
}

void RemoteWorkspaceBackend::failAllPending(const QString& code, const QString& error) {
    std::vector<std::shared_ptr<PendingRequest>> list;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_toolsCheckReqId = 0;
        list.reserve(m_pending.size());
        for (auto& kv : m_pending) list.push_back(std::move(kv.second));
        m_pending.clear();
    }
    for (auto& req : list) {
        std::lock_guard<std::mutex> rlk(req->mu);
        if (!req->done) {
            req->done = true;
            req->transportErrorCode = code;
            req->transportError = error;
        }
        req->cv.notify_all();
    }
}

bool RemoteWorkspaceBackend::ensureChannelOpen(int& fd, QByteArray& inbuf) {
    if (fd >= 0) return true;
    if (m_paused.load(std::memory_order_acquire) || !m_transport || !m_transport->isConnected() ||
        !m_supported.load(std::memory_order_acquire))
        return false;

    QString err;
    const int newFd = m_transport->openChannel(3000, &err, &m_stopping);
    if (newFd < 0) return false;

    const QByteArray hello = cortlandd::encodeHello(cortlandd::kProtocolVersion);
    if (!cortlandd::writeAllFd(newFd, hello.constData(), hello.size(), 3000)) {
        ::close(newFd);
        return false;
    }
    cortlandd::Frame ack;
    if (!cortlandd::readFrameExactFd(newFd, ack, 3000) || ack.type != cortlandd::FrameType::HelloAck) {
        ::close(newFd);
        return false;
    }
    uint32_t serverVer = 0;
    bool ok = false;
    QString ackErr;
    if (!cortlandd::decodeHelloAck(ack.payload, serverVer, ok, ackErr) || !ok || serverVer < 2) {
        ::close(newFd);
        return false;
    }

    ::fcntl(newFd, F_SETFL, ::fcntl(newFd, F_GETFL) | O_NONBLOCK);
    fd = newFd;
    inbuf.clear();
    return true;
}

void RemoteWorkspaceBackend::sendAllWatches(QByteArray& outbox) {
    std::lock_guard<std::mutex> lk(m_mu);
    for (const auto& kv : m_watches) {
        const RemoteWatch& w = kv.second;
        outbox.append(encodeWatchAdd(w.id, w.kind, w.root, w.paths));
    }
}

void RemoteWorkspaceBackend::runLoop() {
    int fd = -1;
    QByteArray inbuf;
    QByteArray outbox;
    qsizetype outOffset = 0;

    const auto closeChannel = [&]() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        inbuf.clear();
        outbox.clear();
        outOffset = 0;
    };

    while (!m_stopping.load(std::memory_order_acquire)) {
        if (m_forceCloseChannel.exchange(false, std::memory_order_acq_rel) || !isConnected()) {
            if (fd >= 0) {
                closeChannel();
                failAllPending(QStringLiteral("disconnected"), disconnectedMessage());
            }
        }

        bool hasWork = false;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            hasWork = !m_outQueue.isEmpty() || !m_watches.empty() || !m_pending.empty();
        }

        if (fd < 0 && hasWork && isConnected() && m_supported.load(std::memory_order_acquire)) {
            if (ensureChannelOpen(fd, inbuf)) {
                sendAllWatches(outbox);
            } else {
                // Avoid tight spin if openChannel fails transiently.
                pollfd wp{m_wakePipe[0], POLLIN, 0};
                ::poll(&wp, 1, 100);
                char drain[64];
                while (m_wakePipe[0] >= 0 && ::read(m_wakePipe[0], drain, sizeof(drain)) > 0) {}
                continue;
            }
        }

        {
            std::lock_guard<std::mutex> lk(m_mu);
            if (!m_outQueue.isEmpty()) {
                if (fd >= 0) outbox.append(m_outQueue);
                m_outQueue.clear();
            }
        }

        pollfd pfds[2];
        int nfds = 0;
        pfds[nfds++] = {m_wakePipe[0], POLLIN, 0};
        if (fd >= 0) {
            short ev = POLLIN;
            if (outOffset < outbox.size()) ev |= POLLOUT;
            pfds[nfds++] = {fd, ev, 0};
        }

        const int rc = ::poll(pfds, nfds, 250);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[0].revents & POLLIN) {
            char drain[64];
            while (m_wakePipe[0] >= 0 && ::read(m_wakePipe[0], drain, sizeof(drain)) > 0) {}
        }

        if (fd < 0 || nfds < 2) continue;

        if (pfds[1].revents & POLLOUT) {
            while (outOffset < outbox.size()) {
                const ssize_t n =
                    ::send(fd, outbox.constData() + outOffset, size_t(outbox.size() - outOffset), MSG_NOSIGNAL);
                if (n > 0) {
                    outOffset += n;
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                closeChannel();
                failAllPending(QStringLiteral("disconnected"), disconnectedMessage());
                break;
            }
            if (outOffset >= outbox.size()) {
                outbox.clear();
                outOffset = 0;
            } else if (outOffset > 65536) {
                outbox.remove(0, outOffset);
                outOffset = 0;
            }
        }

        if (fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buf[65536];
            bool broken = false;
            while (true) {
                const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n > 0) {
                    inbuf.append(buf, qsizetype(n));
                    continue;
                }
                if (n == 0) {
                    broken = true;
                    break;
                }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                broken = true;
                break;
            }

            cortlandd::Frame frame;
            while (true) {
                const auto dr = cortlandd::decodeFrame(inbuf, frame);
                if (dr == cortlandd::DecodeResult::NeedMore) break;
                if (dr == cortlandd::DecodeResult::Invalid) {
                    broken = true;
                    break;
                }
                if (frame.type == cortlandd::FrameType::FsResponse) {
                    const QJsonObject obj = QJsonDocument::fromJson(frame.payload).object();
                    const quint64 id = quint64(obj.value(QStringLiteral("id")).toInteger(0));
                    std::shared_ptr<PendingRequest> req;
                    bool isToolsCheck = false;
                    {
                        std::lock_guard<std::mutex> lk(m_mu);
                        if (id != 0 && id == m_toolsCheckReqId) {
                            m_toolsCheckReqId = 0;
                            isToolsCheck = true;
                        } else if (auto it = m_pending.find(id); it != m_pending.end()) {
                            req = std::move(it->second);
                            m_pending.erase(it);
                        }
                    }
                    if (isToolsCheck) {
                        if (obj.value(QStringLiteral("ok")).toBool(false)) {
                            const QJsonObject tools = obj.value(QStringLiteral("tools")).toObject();
                            if (tools.contains(QStringLiteral("git"))) {
                                const bool missing = !tools.value(QStringLiteral("git")).toBool(true);
                                if (m_gitMissing.exchange(missing, std::memory_order_acq_rel) != missing) {
                                    QMetaObject::invokeMethod(this, &WorkspaceBackend::gitMissingChanged,
                                                              Qt::QueuedConnection);
                                }
                            }
                        }
                    } else if (req) {
                        std::lock_guard<std::mutex> rlk(req->mu);
                        req->response = obj;
                        req->done = true;
                        req->cv.notify_all();
                    }
                } else if (frame.type == cortlandd::FrameType::FsEvent) {
                    const QJsonObject obj = QJsonDocument::fromJson(frame.payload).object();
                    const quint64 watchId = quint64(obj.value(QStringLiteral("watchId")).toInteger(0));
                    QStringList paths;
                    for (const QJsonValue& v : obj.value(QStringLiteral("paths")).toArray()) paths << v.toString();
                    std::function<void(const QStringList&)> cb;
                    {
                        std::lock_guard<std::mutex> lk(m_mu);
                        if (auto it = m_watches.find(watchId); it != m_watches.end()) cb = it->second.callback;
                    }
                    if (cb) {
                        QMetaObject::invokeMethod(
                            this, [cb = std::move(cb), paths]() { cb(paths); }, Qt::QueuedConnection);
                    }
                } else if (frame.type == cortlandd::FrameType::Error) {
                    const QString errText = QString::fromUtf8(frame.payload);
                    if (errText.contains(QLatin1String("unknown frame type"), Qt::CaseInsensitive)) {
                        m_supported.store(false, std::memory_order_release);
                        failAllPending(
                            QStringLiteral("unsupported"),
                            QStringLiteral("Update cortlandd on %1 to browse remote files.").arg(hostName()));
                        QMetaObject::invokeMethod(this, &WorkspaceBackend::connectionChanged, Qt::QueuedConnection);
                    } else {
                        failAllPending(QStringLiteral("daemon_error"), errText);
                    }
                }
            }

            if (broken) {
                closeChannel();
                failAllPending(QStringLiteral("disconnected"), disconnectedMessage());
            }
        }
    }

    closeChannel();
}

QJsonObject RemoteWorkspaceBackend::sendRequest(QJsonObject req, int timeoutMs,
                                                const std::shared_ptr<std::atomic<bool>>& cancel,
                                                const QString& actionForDisconnect) {
    if (QCoreApplication::instance() && QThread::currentThread() == QCoreApplication::instance()->thread()) {
        static std::mutex warnMu;
        static QSet<QString> warnedOps;
        const QString op = req.value(QStringLiteral("op")).toString();
        bool shouldWarn = false;
        {
            std::lock_guard<std::mutex> lk(warnMu);
            if (!warnedOps.contains(op)) {
                warnedOps.insert(op);
                shouldWarn = true;
            }
        }
        if (shouldWarn) {
            qWarning("RemoteWorkspaceBackend::sendRequest('%s') called on GUI thread; move RPC off the GUI thread",
                     qPrintable(op));
        }
    }
    if (!isSupported()) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("code"), QStringLiteral("unsupported")},
            {QStringLiteral("error"),
             QStringLiteral("Update cortlandd on %1 to browse remote files.").arg(hostName())},
        };
    }
    if (!isConnected() || m_stopping.load(std::memory_order_acquire)) {
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("code"), QStringLiteral("disconnected")},
            {QStringLiteral("error"), disconnectedMessage(actionForDisconnect)},
        };
    }

    const quint64 id = m_nextReqId.fetch_add(1, std::memory_order_relaxed);
    req[QStringLiteral("id")] = qint64(id);

    auto pending = std::make_shared<PendingRequest>();
    pending->id = id;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_pending.emplace(id, pending);
        m_outQueue.append(cortlandd::encodeJsonFrame(cortlandd::FrameType::FsRequest, req));
    }
    wakeIoThread();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(100, timeoutMs));
    std::unique_lock<std::mutex> rlk(pending->mu);
    while (!pending->done) {
        if (m_stopping.load(std::memory_order_acquire)) {
            rlk.unlock();
            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_pending.erase(id);
            }
            return {
                {QStringLiteral("ok"), false},
                {QStringLiteral("code"), QStringLiteral("disconnected")},
                {QStringLiteral("error"), disconnectedMessage(actionForDisconnect)},
            };
        }
        if (cancel && cancel->load(std::memory_order_acquire)) {
            rlk.unlock();
            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_pending.erase(id);
                m_outQueue.append(cortlandd::encodeJsonFrame(cortlandd::FrameType::FsCancel,
                                                             {{QStringLiteral("id"), qint64(id)}}));
            }
            wakeIoThread();
            return {
                {QStringLiteral("ok"), false},
                {QStringLiteral("code"), QStringLiteral("cancelled")},
                {QStringLiteral("error"), QStringLiteral("Request cancelled")},
            };
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            rlk.unlock();
            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_pending.erase(id);
                m_outQueue.append(cortlandd::encodeJsonFrame(cortlandd::FrameType::FsCancel,
                                                             {{QStringLiteral("id"), qint64(id)}}));
            }
            wakeIoThread();
            return {
                {QStringLiteral("ok"), false},
                {QStringLiteral("code"), QStringLiteral("timeout")},
                {QStringLiteral("error"), QStringLiteral("Remote request timed out")},
            };
        }
        const auto slice = std::min(deadline - now, std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                       std::chrono::milliseconds(25)));
        pending->cv.wait_for(rlk, slice);
    }

    if (!pending->transportErrorCode.isEmpty()) {
        const QString err = pending->transportErrorCode == QLatin1String("disconnected")
                                ? disconnectedMessage(actionForDisconnect)
                                : pending->transportError;
        return {
            {QStringLiteral("ok"), false},
            {QStringLiteral("code"), pending->transportErrorCode},
            {QStringLiteral("error"), err},
        };
    }
    return pending->response;
}

workspace::ListDirResult RemoteWorkspaceBackend::listDir(const QString& root, const QString& path, bool showHidden) {
    workspace::ListDirResult res;
    const QJsonObject obj = sendRequest(
        {
            {QStringLiteral("op"), QStringLiteral("list_dir")},
            {QStringLiteral("root"), root},
            {QStringLiteral("path"), path},
            {QStringLiteral("showHidden"), showHidden},
        },
        15000, nullptr, QStringLiteral("browse files"));
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        res.code = obj.value(QStringLiteral("code")).toString();
        res.error = obj.value(QStringLiteral("error")).toString();
        return res;
    }
    const QJsonArray arr = obj.value(QStringLiteral("entries")).toArray();
    res.entries.reserve(arr.size());
    for (const QJsonValue& v : arr) {
        const QJsonObject e = v.toObject();
        workspace::DirEntry d;
        d.name = e.value(QStringLiteral("name")).toString();
        d.path = e.value(QStringLiteral("path")).toString();
        d.isDir = e.value(QStringLiteral("isDir")).toBool();
        d.isSymlink = e.value(QStringLiteral("isSymlink")).toBool();
        d.isHidden = e.value(QStringLiteral("isHidden")).toBool();
        d.size = e.value(QStringLiteral("size")).toInteger();
        d.mtimeMs = e.value(QStringLiteral("mtimeMs")).toInteger();
        res.entries.push_back(std::move(d));
    }
    res.truncated = obj.value(QStringLiteral("truncated")).toBool(false);
    res.ok = true;
    return res;
}

workspace::StatResult RemoteWorkspaceBackend::stat(const QString& root, const QString& path, bool computeHash) {
    workspace::StatResult res;
    const QJsonObject obj = sendRequest(
        {
            {QStringLiteral("op"), QStringLiteral("stat")},
            {QStringLiteral("root"), root},
            {QStringLiteral("path"), path},
            {QStringLiteral("hash"), computeHash},
        },
        10000, nullptr);
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        res.code = obj.value(QStringLiteral("code")).toString();
        res.error = obj.value(QStringLiteral("error")).toString();
        return res;
    }
    res.ok = true;
    res.exists = obj.value(QStringLiteral("exists")).toBool();
    res.isFile = obj.value(QStringLiteral("isFile")).toBool();
    res.isDir = obj.value(QStringLiteral("isDir")).toBool();
    res.isSymlink = obj.value(QStringLiteral("isSymlink")).toBool();
    res.size = obj.value(QStringLiteral("size")).toInteger(-1);
    res.mtimeMs = obj.value(QStringLiteral("mtimeMs")).toInteger(0);
    res.sha256 = obj.value(QStringLiteral("sha256")).toString();
    res.writable = obj.value(QStringLiteral("writable")).toBool(true);
    res.ownedByCurrentUser = obj.value(QStringLiteral("ownedByCurrentUser")).toBool(true);
    res.owner = obj.value(QStringLiteral("owner")).toString();
    return res;
}

workspace::ReadFileResult RemoteWorkspaceBackend::readFile(const QString& root, const QString& path, qint64 maxBytes,
                                                           bool allowBinary) {
    workspace::ReadFileResult res;
    const QJsonObject obj = sendRequest(
        {
            {QStringLiteral("op"), QStringLiteral("read_file")},
            {QStringLiteral("root"), root},
            {QStringLiteral("path"), path},
            {QStringLiteral("maxBytes"), maxBytes},
            {QStringLiteral("allowBinary"), allowBinary},
        },
        20000, nullptr, QStringLiteral("open files"));
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        res.code = obj.value(QStringLiteral("code")).toString();
        res.error = obj.value(QStringLiteral("error")).toString();
        res.size = obj.value(QStringLiteral("size")).toInteger(-1);
        return res;
    }
    res.ok = true;
    res.size = obj.value(QStringLiteral("size")).toInteger(-1);
    res.mtimeMs = obj.value(QStringLiteral("mtimeMs")).toInteger(0);
    res.sha256 = obj.value(QStringLiteral("sha256")).toString();
    res.binary = obj.value(QStringLiteral("binary")).toBool(false);
    res.truncated = obj.value(QStringLiteral("truncated")).toBool(false);
    res.writable = obj.value(QStringLiteral("writable")).toBool(true);
    res.ownedByCurrentUser = obj.value(QStringLiteral("ownedByCurrentUser")).toBool(true);
    res.owner = obj.value(QStringLiteral("owner")).toString();
    if (obj.contains(QStringLiteral("bytesBase64"))) {
        res.bytes = QByteArray::fromBase64(obj.value(QStringLiteral("bytesBase64")).toString().toLatin1());
    }
    return res;
}

workspace::WriteFileResult RemoteWorkspaceBackend::writeFile(const QString& root, const QString& path,
                                                             const QByteArray& bytes,
                                                             const workspace::WriteConflictCheck& check,
                                                             bool overwrite) {
    workspace::WriteFileResult res;
    QJsonObject req{
        {QStringLiteral("op"), QStringLiteral("write_file")},
        {QStringLiteral("root"), root},
        {QStringLiteral("path"), path},
        {QStringLiteral("bytesBase64"), QString::fromLatin1(bytes.toBase64())},
        {QStringLiteral("overwrite"), overwrite},
    };
    if (check.hasMtime) req[QStringLiteral("expectedMtimeMs")] = check.expectedMtimeMs;
    if (check.hasSize) req[QStringLiteral("expectedSize")] = check.expectedSize;
    if (!check.expectedSha256.isEmpty()) req[QStringLiteral("expectedSha256")] = check.expectedSha256;

    const QJsonObject obj = sendRequest(req, 20000, nullptr, QStringLiteral("save"));
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        res.code = obj.value(QStringLiteral("code")).toString();
        res.error = obj.value(QStringLiteral("error")).toString();
        return res;
    }
    res.ok = true;
    res.size = obj.value(QStringLiteral("size")).toInteger(-1);
    res.mtimeMs = obj.value(QStringLiteral("mtimeMs")).toInteger(0);
    res.sha256 = obj.value(QStringLiteral("sha256")).toString();
    return res;
}

workspace::SearchResult RemoteWorkspaceBackend::search(const QString& root, const QString& directory,
                                                       const QString& query, int maxResults, int timeoutMs,
                                                       const std::shared_ptr<std::atomic<bool>>& cancel,
                                                       const QString& /*programOverride*/,
                                                       bool /*programOverrideIsRipgrep*/) {
    workspace::SearchResult res;
    const QJsonObject obj = sendRequest(
        {
            {QStringLiteral("op"), QStringLiteral("search")},
            {QStringLiteral("root"), root},
            {QStringLiteral("path"), directory},
            {QStringLiteral("query"), query},
            {QStringLiteral("maxResults"), maxResults},
            {QStringLiteral("timeoutMs"), timeoutMs},
        },
        timeoutMs + 5000, cancel, QStringLiteral("search"));
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        res.code = obj.value(QStringLiteral("code")).toString();
        res.error = obj.value(QStringLiteral("error")).toString();
        const QString broadRoot = obj.value(QStringLiteral("broadRoot")).toString();
        if (!broadRoot.isEmpty()) {
            const QString host = hostName().isEmpty() ? QStringLiteral("remote host") : hostName();
            const auto kind = (broadRoot == QLatin1String("home")) ? search::BroadRootKind::Home
                                                                   : search::BroadRootKind::Other;
            res.error = search::broadRootMessage(kind, host);
        }
        res.outcome = search::Outcome::Failed;
        return res;
    }
    const QString outcome = obj.value(QStringLiteral("outcome")).toString();
    if (outcome == QLatin1String("capped")) res.outcome = search::Outcome::CappedAtLimit;
    else if (outcome == QLatin1String("timeout")) res.outcome = search::Outcome::StoppedByTimeout;
    else if (outcome == QLatin1String("failed")) res.outcome = search::Outcome::Failed;
    else res.outcome = search::Outcome::Complete;

    const QJsonArray arr = obj.value(QStringLiteral("matches")).toArray();
    res.matches.reserve(arr.size());
    for (const QJsonValue& v : arr) {
        const QJsonObject m = v.toObject();
        res.matches.push_back({
            m.value(QStringLiteral("path")).toString(),
            m.value(QStringLiteral("line")).toInt(),
            m.value(QStringLiteral("start")).toInt(),
            m.value(QStringLiteral("length")).toInt(),
            m.value(QStringLiteral("text")).toString(),
        });
    }
    res.ok = true;
    return res;
}

git::ProcessResult RemoteWorkspaceBackend::runGit(const QString& root, const QStringList& args,
                                                  const git::RunOptions& options,
                                                  const std::shared_ptr<std::atomic<bool>>& cancel) {
    git::ProcessResult res;
    if (m_gitMissing.load(std::memory_order_acquire)) {
        res.started = false;
        res.gitMissing = true;
        res.startError = gitMissingMessage();
        return res;
    }
    QJsonArray argsArr;
    for (const QString& a : args) argsArr.append(a);
    QJsonArray next;
    for (const QStringList& command : options.next) next.append(QJsonArray::fromStringList(command));
    const QJsonObject obj = sendRequest(
        {
            {QStringLiteral("op"), QStringLiteral("git")},
            {QStringLiteral("next"), next},
            {QStringLiteral("root"), root},
            {QStringLiteral("args"), argsArr},
            {QStringLiteral("optionalLocks"), options.optionalLocks},
            {QStringLiteral("timeoutMs"), options.timeoutMs},
        },
        std::min(options.timeoutMs + 5000, 30 * 60 * 1000 + 5000), cancel, QStringLiteral("run git"));
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        res.started = false;
        res.startError = obj.value(QStringLiteral("error")).toString();
        return res;
    }
    res.started = obj.value(QStringLiteral("started")).toBool(false);
    res.refused = obj.value(QStringLiteral("refused")).toBool(false);
    res.timedOut = obj.value(QStringLiteral("timedOut")).toBool(false);
    res.exitCode = obj.value(QStringLiteral("exitCode")).toInt(-1);
    res.startError = obj.value(QStringLiteral("startError")).toString();
    res.stdoutBytes = QByteArray::fromBase64(obj.value(QStringLiteral("stdoutBase64")).toString().toLatin1());
    res.stderrBytes = QByteArray::fromBase64(obj.value(QStringLiteral("stderrBase64")).toString().toLatin1());
    for (const QJsonValue& f : obj.value(QStringLiteral("unfiltered")).toArray()) res.unfiltered << f.toString();
    res.skippedHooks = gitguard::SkippedHooks::fromJson(obj.value(QStringLiteral("skippedHooks")).toObject());
    const bool missing = obj.value(QStringLiteral("gitMissing")).toBool(false) ||
                         (!res.started && !res.refused &&
                          (res.startError.contains(QLatin1String("No such file or directory"), Qt::CaseInsensitive) ||
                           res.startError.contains(QLatin1String("not found"), Qt::CaseInsensitive)));
    if (missing) {
        res.gitMissing = true;
        res.startError = gitMissingMessage();
        if (!m_gitMissing.exchange(true, std::memory_order_acq_rel)) {
            QMetaObject::invokeMethod(this, &WorkspaceBackend::gitMissingChanged, Qt::QueuedConnection);
        }
    }
    return res;
}

workspace::HeadResult RemoteWorkspaceBackend::headAt(const QString& root, const QString& directory) {
    workspace::HeadResult res;
    if (m_gitMissing.load(std::memory_order_acquire)) {
        res.ok = true;
        return res;
    }
    const QJsonObject obj = sendRequest(
        {
            {QStringLiteral("op"), QStringLiteral("head")},
            {QStringLiteral("root"), root},
            {QStringLiteral("path"), directory},
        },
        5000, nullptr);
    if (!obj.value(QStringLiteral("ok")).toBool(false)) {
        res.code = obj.value(QStringLiteral("code")).toString();
        res.error = obj.value(QStringLiteral("error")).toString();
        return res;
    }
    res.ok = true;
    res.root = obj.value(QStringLiteral("root")).toString();
    res.branch = obj.value(QStringLiteral("branch")).toString();
    res.linkedWorktree = obj.value(QStringLiteral("linkedWorktree")).toBool(false);
    return res;
}

quint64 RemoteWorkspaceBackend::addWatch(workspace::WatchKind kind, const QString& root, const QStringList& paths,
                                         std::function<void(const QStringList&)> callback) {
    if (root.isEmpty() || paths.isEmpty() || !callback) return 0;
    const quint64 id = m_nextWatchId.fetch_add(1, std::memory_order_relaxed);
    const QByteArray frame = encodeWatchAdd(id, kind, root, paths);
    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_watches.emplace(id, RemoteWatch{id, kind, root, paths, std::move(callback)});
        if (isConnected() && isSupported()) m_outQueue.append(frame);
    }
    wakeIoThread();
    return id;
}

void RemoteWorkspaceBackend::removeWatch(quint64 watchId) {
    if (watchId == 0) return;
    const QByteArray frame = cortlandd::encodeJsonFrame(cortlandd::FrameType::FsWatch, {
        {QStringLiteral("watchId"), qint64(watchId)},
        {QStringLiteral("action"), QStringLiteral("remove")},
    });
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_watches.erase(watchId) == 0) return;
        if (isConnected() && isSupported()) m_outQueue.append(frame);
    }
    wakeIoThread();
}
