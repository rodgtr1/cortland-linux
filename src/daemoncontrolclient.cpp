#include "daemoncontrolclient.h"

#include "daemonpty.h"
#include "remotetransport.h"

#include <QFile>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QSocketNotifier>
#include <QSysInfo>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

bool isCancelled(const std::atomic<bool>* cancel) {
    return cancel && cancel->load(std::memory_order_relaxed);
}

struct OwnedControlFd {
    std::shared_ptr<int> fd;
    OwnedControlFd() = default;
    explicit OwnedControlFd(int raw)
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

int connectUnixBounded(const QString& path, int timeoutMs, QString& errOut, bool* timedOutOut = nullptr,
                       const std::atomic<bool>* cancel = nullptr) {
    if (timedOutOut) *timedOutOut = false;
    if (isCancelled(cancel)) {
        errOut = QStringLiteral("cancelled");
        return -1;
    }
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
    if (rc < 0 && errno != EINPROGRESS && errno != EAGAIN) {
        errOut = QString::fromLocal8Bit(std::strerror(errno));
        ::close(fd);
        return -1;
    }
    if (rc < 0) {
        QElapsedTimer timer;
        timer.start();
        while (true) {
            if (isCancelled(cancel)) {
                errOut = QStringLiteral("cancelled");
                ::close(fd);
                return -1;
            }
            const int remaining = timeoutMs - int(timer.elapsed());
            if (remaining <= 0) {
                if (timedOutOut) *timedOutOut = true;
                errOut = QStringLiteral("connect to cortlandd timed out");
                ::close(fd);
                return -1;
            }
            pollfd p{fd, POLLOUT, 0};
            const int slice = cancel ? std::min(remaining, 50) : remaining;
            const int prc = ::poll(&p, 1, slice);
            if (prc < 0) {
                if (errno == EINTR) continue;
                errOut = QString::fromLocal8Bit(std::strerror(errno));
                ::close(fd);
                return -1;
            }
            if (prc == 0) continue;
            int soErr = 0;
            socklen_t len = sizeof(soErr);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) < 0 || soErr != 0) {
                errOut = QString::fromLocal8Bit(std::strerror(soErr ? soErr : errno));
                ::close(fd);
                return -1;
            }
            break;
        }
    }
    return fd;
}

bool writeAllFdCancellable(int fd, const QByteArray& data, int timeoutMs, const std::atomic<bool>* cancel = nullptr) {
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

bool readFrameSyncBuf(int fd, QByteArray& inbuf, cortlandd::Frame& out, int timeoutMs, bool* timedOutOut = nullptr,
                      const std::atomic<bool>* cancel = nullptr) {
    if (timedOutOut) *timedOutOut = false;
    QElapsedTimer timer;
    timer.start();
    while (true) {
        if (isCancelled(cancel)) return false;
        const cortlandd::DecodeResult r = cortlandd::decodeFrame(inbuf, out);
        if (r == cortlandd::DecodeResult::Ok) return true;
        if (r == cortlandd::DecodeResult::Invalid) return false;
        const int remaining = timeoutMs - int(timer.elapsed());
        if (remaining <= 0) {
            if (timedOutOut) *timedOutOut = true;
            return false;
        }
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

struct ControlAttachResult {
    bool ok = false;
    OwnedControlFd fd;
    QByteArray inbuf;
    QJsonObject snapshot;
    QString windowToken;
    QString windowId;
    QStringList capabilities;
    QJsonObject tools;
    bool alreadyAttached = false;
    bool supportsTakeover = false;
    QJsonObject attachedWindow;
    bool displacedPrevious = false;
    QJsonObject previousWindow;
    bool timedOut = false;
    bool supportsMultiAttach = false;
    QString error;
};

std::atomic<bool> g_checksAllForTesting{false};

ControlAttachResult performControlAttachWorker(const QString& daemonSocketPath, const QString& controlSocketPath,
                                               bool sessionAutoApprove, const QStringList& windowEnv,
                                               const QJsonObject& initialTasks, const QString& windowToken,
                                               const QString& windowLabel, bool takeover, bool multiAttach,
                                               const QString& approvalMode, const QString& sandboxApprovalMode,
                                               int timeoutMs, const std::atomic<bool>* cancel = nullptr) {
    ControlAttachResult res;
    const int budget = std::max(100, timeoutMs);
    QElapsedTimer clock;
    clock.start();
    auto remaining = [&] { return std::max(1, budget - int(clock.elapsed())); };

    const bool remote = DaemonPty::isRemoteMode();
    QString connErr;
    bool stepTimedOut = false;
    int rawFd = -1;
    if (remote) {
        RemoteTransport* rt = DaemonPty::remoteTransport();
        if (!rt || !rt->isConnected()) {
            res.error = (rt && !rt->lastError().isEmpty()) ? rt->lastError()
                                                           : QStringLiteral("remote transport is not connected");
            return res;
        }
        rawFd = rt->openChannel(remaining(), &connErr, cancel);
    } else {
        rawFd = connectUnixBounded(daemonSocketPath, remaining(), connErr, &stepTimedOut, cancel);
    }
    if (rawFd < 0) {
        res.timedOut = stepTimedOut;
        res.error = connErr;
        return res;
    }
    OwnedControlFd owned(rawFd);
    QByteArray inbuf;

    auto fail = [&](const QString& reason, bool timedOut = false) -> ControlAttachResult {
        res.timedOut = timedOut;
        res.error = reason;
        return res;
    };

    // 1. Handshake (v2).
    const QByteArray hello = cortlandd::encodeHello(cortlandd::kProtocolVersion);
    if (!writeAllFdCancellable(owned.get(), hello, remaining(), cancel))
        return fail(QStringLiteral("failed to send Hello"), !isCancelled(cancel) && clock.elapsed() >= budget);

    cortlandd::Frame helloAck;
    if (!readFrameSyncBuf(owned.get(), inbuf, helloAck, remaining(), &stepTimedOut, cancel) ||
        helloAck.type != cortlandd::FrameType::HelloAck)
        return fail(QStringLiteral("did not receive HelloAck"), stepTimedOut);

    uint32_t serverVersion = 0;
    bool ok = false;
    QString hsErr, serverBuild;
    if (!cortlandd::decodeHelloAck(helloAck.payload, serverVersion, ok, hsErr, &serverBuild) || !ok || serverVersion < 2)
        return fail(hsErr.isEmpty() ? QStringLiteral("incompatible cortlandd version") : hsErr);

    // 2. WindowAttach with bounded timeout.
    QJsonObject req{{QStringLiteral("sessionAutoApprove"), sessionAutoApprove},
                    // Runs its panes' proof commands where their checks run (proof_run).
                    {QStringLiteral("proofRuns"), true}};
    if (!g_checksAllForTesting) {
        // Leaves a headless session's checks to cortlandd, even while showing
        // it, and a queue worker's in a tab too.
        req[QStringLiteral("headlessChecks")] = true;
        req[QStringLiteral("queueChecks")] = true;
    }
    if (remote) {
        req[QStringLiteral("remote")] = true;
        if (!approvalMode.isEmpty()) req[QStringLiteral("approvalMode")] = approvalMode;
        if (!sandboxApprovalMode.isEmpty()) req[QStringLiteral("sandboxApprovalMode")] = sandboxApprovalMode;
    }
    if (!windowToken.isEmpty()) req[QStringLiteral("windowToken")] = windowToken;
    if (!windowLabel.isEmpty()) req[QStringLiteral("windowLabel")] = windowLabel;
    if (takeover) req[QStringLiteral("takeover")] = true;
    // Side-by-side attach (Step 4b); never combined with takeover.
    else if (multiAttach) req[QStringLiteral("multiAttach")] = true;
    if (!remote && !controlSocketPath.isEmpty()) req[QStringLiteral("controlSocketPath")] = controlSocketPath;
    if (!remote) {
        req[QStringLiteral("windowEnv")] = QJsonArray::fromStringList(windowEnv);
        if (initialTasks.value(QStringLiteral("tasks")).isArray() &&
            !initialTasks.value(QStringLiteral("tasks")).toArray().isEmpty()) {
            req[QStringLiteral("initialTasks")] = initialTasks.value(QStringLiteral("tasks")).toArray();
        }
        if (initialTasks.value(QStringLiteral("parentOf")).isObject() &&
            !initialTasks.value(QStringLiteral("parentOf")).toObject().isEmpty()) {
            req[QStringLiteral("initialParentOf")] = initialTasks.value(QStringLiteral("parentOf")).toObject();
        }
    }
    const QByteArray attachFrame = cortlandd::encodeJsonFrame(cortlandd::FrameType::WindowAttach, req);
    if (!writeAllFdCancellable(owned.get(), attachFrame, remaining(), cancel))
        return fail(QStringLiteral("failed to send WindowAttach"), !isCancelled(cancel) && clock.elapsed() >= budget);

    cortlandd::Frame ack;
    if (!readFrameSyncBuf(owned.get(), inbuf, ack, remaining(), &stepTimedOut, cancel))
        return fail(QStringLiteral("timed out or closed waiting for WindowAttachAck"), stepTimedOut);
    if (ack.type == cortlandd::FrameType::Error)
        return fail(QString::fromUtf8(ack.payload));
    if (ack.type != cortlandd::FrameType::WindowAttachAck)
        return fail(QStringLiteral("unexpected frame in response to WindowAttach"));

    const QJsonObject ackObj = QJsonDocument::fromJson(ack.payload).object();
    if (!ackObj.value(QStringLiteral("ok")).toBool(false)) {
        res.alreadyAttached = ackObj.value(QStringLiteral("already_attached")).toBool(false);
        res.supportsTakeover = ackObj.value(QStringLiteral("supportsTakeover")).toBool(false);
        res.supportsMultiAttach = ackObj.value(QStringLiteral("supportsMultiAttach")).toBool(false);
        if (ackObj.value(QStringLiteral("attachedWindow")).isObject()) {
            res.attachedWindow = ackObj.value(QStringLiteral("attachedWindow")).toObject();
        }
        return fail(ackObj.value(QStringLiteral("error")).toString(QStringLiteral("WindowAttach rejected")));
    }
    if (!remote && !ackObj.value(QStringLiteral("ownsControlSocket")).toBool(false))
        return fail(QStringLiteral("cortlandd does not own control socket"));

    res.ok = true;
    res.fd = std::move(owned);
    res.inbuf = std::move(inbuf);
    res.snapshot = ackObj.value(QStringLiteral("snapshot")).toObject();
    res.windowToken = ackObj.value(QStringLiteral("windowToken")).toString();
    res.windowId = ackObj.value(QStringLiteral("windowId")).toString();
    res.displacedPrevious = ackObj.value(QStringLiteral("displacedPrevious")).toBool(false);
    if (ackObj.value(QStringLiteral("previousWindow")).isObject()) {
        res.previousWindow = ackObj.value(QStringLiteral("previousWindow")).toObject();
    }
    for (const QJsonValue& v : ackObj.value(QStringLiteral("capabilities")).toArray()) {
        const QString c = v.toString();
        if (!c.isEmpty()) res.capabilities << c;
    }
    if (ackObj.value(QStringLiteral("tools")).isObject()) {
        res.tools = ackObj.value(QStringLiteral("tools")).toObject();
    }
    return res;
}

} // namespace

DaemonControlClient::DaemonControlClient(QObject* parent) : QObject(parent) {}

DaemonControlClient::~DaemonControlClient() { detach(); }

QString DaemonControlClient::defaultWindowLabel(bool remote) {
    QString host = QSysInfo::machineHostName().trimmed();
    if (host.isEmpty()) host = QStringLiteral("this window");
    return QStringLiteral("%1 (%2)").arg(host, remote ? QStringLiteral("remote") : QStringLiteral("local"));
}

QString DaemonControlClient::conflictWindowLabel() const {
    const QString label = m_attachedWindow.value(QStringLiteral("label")).toString().trimmed();
    return label.isEmpty() ? QStringLiteral("another window") : label;
}

void DaemonControlClient::setPendingTakeover(bool on) {
    if (m_pendingTakeover == on) return;
    m_pendingTakeover = on;
    emit takeoverStateChanged();
}

void DaemonControlClient::setTargetName(const QString& name) {
    if (m_targetName == name) return;
    m_targetName = name;
    emit takeoverStateChanged();
}

bool DaemonControlClient::attach(const QString& daemonSocketPath, const QString& controlSocketPath,
                                 bool sessionAutoApprove, int timeoutMs, bool takeover) {
    detach();
    m_detaching = false;
    return attachInternal(daemonSocketPath, controlSocketPath, sessionAutoApprove, timeoutMs, takeover);
}

bool DaemonControlClient::attachInternal(const QString& daemonSocketPath, const QString& controlSocketPath,
                                         bool sessionAutoApprove, int timeoutMs, bool takeover) {
    closeSocket();
    m_attached = false;
    m_ownsControlSocket = false;
    m_alreadyAttached = false;
    m_supportsTakeover = false;
    m_supportsMultiAttach = false;
    m_attachedWindow = QJsonObject{};
    m_displacedPrevious = false;
    m_previousWindow = QJsonObject{};
    m_timedOut = false;
    m_daemonSocketPath = daemonSocketPath;
    m_controlSocketPath = controlSocketPath;
    m_sessionAutoApprove = sessionAutoApprove;
    m_lastError.clear();
    m_snapshot = QJsonObject{};
    m_capabilities.clear();
    m_tools = QJsonObject{};

    const bool remote = DaemonPty::isRemoteMode();
    const QString label = m_windowLabel.isEmpty() ? defaultWindowLabel(remote) : m_windowLabel;
    const QStringList windowEnv = QProcessEnvironment::systemEnvironment().toStringList();
    const QJsonObject initTasks = m_initialTasksProvider ? m_initialTasksProvider() : QJsonObject{};
    ControlAttachResult res =
        performControlAttachWorker(daemonSocketPath, controlSocketPath, sessionAutoApprove, windowEnv, initTasks,
                                   m_windowToken, label, takeover, m_multiAttach, m_approvalMode,
                                   m_sandboxApprovalMode, timeoutMs,
                                   nullptr);
    if (!res.ok) {
        m_alreadyAttached = res.alreadyAttached;
        m_supportsTakeover = res.supportsTakeover;
        m_supportsMultiAttach = res.supportsMultiAttach;
        m_attachedWindow = std::move(res.attachedWindow);
        m_timedOut = res.timedOut;
        m_lastError = res.error;
        emit takeoverStateChanged();
        return false;
    }

    const bool wasDisplaced = m_displaced;
    m_fd = res.fd.release();
    m_inbuf = std::move(res.inbuf);
    m_attached = true;
    m_ownsControlSocket = true;
    m_displaced = false;
    m_displacedByLabel.clear();
    m_displacedByRemote = false;
    m_displacedAtMs = 0;
    m_pendingTakeover = false;
    m_takeoverError.clear();
    if (!res.windowToken.isEmpty()) m_windowToken = res.windowToken;
    m_windowId = res.windowId;
    m_displacedPrevious = res.displacedPrevious;
    m_previousWindow = std::move(res.previousWindow);
    m_capabilities = std::move(res.capabilities);
    m_tools = std::move(res.tools);
    m_snapshot = std::move(res.snapshot);
    startAsyncIO();
    afterAttach();
    if (wasDisplaced) emit displacedChanged();
    emit takeoverStateChanged();
    return true;
}

void DaemonControlClient::requestTakeover() {
    startTakeover(DaemonPty::isRemoteMode() ? 5000 : 2000);
}

void DaemonControlClient::requestAttachAlongside() {
    startAttachAlongside(DaemonPty::isRemoteMode() ? 5000 : 2000);
}

void DaemonControlClient::startTakeover(int timeoutMs) { startAttachChoice(/*alongside=*/false, timeoutMs); }

void DaemonControlClient::startAttachAlongside(int timeoutMs) { startAttachChoice(/*alongside=*/true, timeoutMs); }

void DaemonControlClient::startAttachChoice(bool alongside, int timeoutMs) {
    if (m_detaching || m_takeoverInFlight) return;
    m_takeoverInFlight = true;
    m_alongsideInFlight = alongside;
    m_takeoverError.clear();
    m_reconnectInFlight = false;
    if (m_reconnectTimer) m_reconnectTimer->stop();
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    const uint64_t gen = ++m_asyncGen;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_cancelFlag = cancel;
    emit takeoverStateChanged();

    const bool wasDisplaced = m_displaced;
    const bool remote = DaemonPty::isRemoteMode();
    const QString daemonSock = m_daemonSocketPath;
    const QString controlSock = m_controlSocketPath;
    const bool sessionAutoApprove = m_sessionAutoApprove;
    const QStringList windowEnv = QProcessEnvironment::systemEnvironment().toStringList();
    const QJsonObject initTasks = m_initialTasksProvider ? m_initialTasksProvider() : QJsonObject{};
    const QString label = m_windowLabel.isEmpty() ? defaultWindowLabel(remote) : m_windowLabel;
    const QString approvalMode = m_approvalMode;
    const QString sandboxApprovalMode = m_sandboxApprovalMode;

    auto* watcher = new QFutureWatcher<ControlAttachResult>(this);
    const QString otherLabel = conflictWindowLabel();
    connect(watcher, &QFutureWatcher<ControlAttachResult>::finished, this,
            [this, watcher, gen, wasDisplaced, alongside, otherLabel] {
        watcher->deleteLater();
        m_takeoverInFlight = false;
        m_alongsideInFlight = false;
        ControlAttachResult res = watcher->result();
        if (m_detaching || gen != m_asyncGen) return;

        if (res.ok) {
            closeSocket();
            m_fd = res.fd.release();
            m_inbuf = std::move(res.inbuf);
            m_attached = true;
            m_ownsControlSocket = true;
            m_alreadyAttached = false;
            m_supportsTakeover = false;
            m_supportsMultiAttach = false;
            m_attachedWindow = QJsonObject{};
            m_timedOut = false;
            m_lastError.clear();
            m_takeoverError.clear();
            m_pendingTakeover = false;
            m_displaced = false;
            m_displacedByLabel.clear();
            m_displacedByRemote = false;
            m_displacedAtMs = 0;
            if (!res.windowToken.isEmpty()) m_windowToken = res.windowToken;
            m_windowId = res.windowId;
            m_displacedPrevious = res.displacedPrevious;
            m_previousWindow = std::move(res.previousWindow);
            m_capabilities = std::move(res.capabilities);
            m_tools = std::move(res.tools);
            m_snapshot = std::move(res.snapshot);
            if (alongside) m_multiAttach = true;
            startAsyncIO();
            afterAttach();
            if (wasDisplaced) emit displacedChanged();
            emit takeoverStateChanged();
            emit reattached(m_snapshot);
            if (alongside) {
                emit alongsideFinished(true, otherLabel);
                return;
            }
            const QString prevLabel = m_previousWindow.value(QStringLiteral("label")).toString();
            emit takeoverFinished(true, prevLabel, wasDisplaced);
            return;
        }
        m_alreadyAttached = res.alreadyAttached;
        m_supportsTakeover = res.supportsTakeover;
        m_supportsMultiAttach = res.supportsMultiAttach;
        m_attachedWindow = std::move(res.attachedWindow);
        m_timedOut = res.timedOut;
        m_lastError = res.error;
        m_takeoverError = res.error;
        emit takeoverStateChanged();
        if (alongside) {
            emit alongsideFinished(false, otherLabel);
            return;
        }
        emit takeoverFinished(false, QString(), wasDisplaced);
    });
    watcher->setFuture(QtConcurrent::run([daemonSock, controlSock, sessionAutoApprove, windowEnv, initTasks, label,
                                          approvalMode, sandboxApprovalMode, timeoutMs, cancel,
                                          alongside]() -> ControlAttachResult {
        return performControlAttachWorker(daemonSock, controlSock, sessionAutoApprove, windowEnv, initTasks,
                                          QString(), label, /*takeover=*/!alongside, /*multiAttach=*/alongside,
                                          approvalMode, sandboxApprovalMode, timeoutMs, cancel.get());
    }));
}

void DaemonControlClient::detach() {
    m_detaching = true;
    ++m_asyncGen;
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    m_reconnectInFlight = false;
    m_restarting = false;
    m_takeoverInFlight = false;
    m_alongsideInFlight = false;
    if (m_reconnectTimer) {
        m_reconnectTimer->stop();
        delete m_reconnectTimer;
        m_reconnectTimer = nullptr;
    }
    closeSocket();
    m_attached = false;
    m_ownsControlSocket = false;
    m_alreadyAttached = false;
    m_supportsTakeover = false;
    m_supportsMultiAttach = false;
    m_attachedWindow = QJsonObject{};
    m_displacedPrevious = false;
    m_previousWindow = QJsonObject{};
    m_pendingTakeover = false;
    m_displaced = false;
    m_displacedByLabel.clear();
    m_displacedByRemote = false;
    m_displacedAtMs = 0;
}

void DaemonControlClient::sendWindowUpdate(const QJsonObject& update) {
    if (m_fd < 0 || !m_attached) return;
    sendAsync(cortlandd::encodeJsonFrame(cortlandd::FrameType::WindowUpdate, update));
}

void DaemonControlClient::sendTabLayout(const QString& tabId, const QJsonObject& layout) {
    sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("tab_layout")},
                      {QStringLiteral("tabId"), tabId},
                      {QStringLiteral("layout"), layout}});
}

void DaemonControlClient::setTabLayout(const QString& tabId, const QVariantMap& layout) {
    if (tabId.isEmpty()) return;
    const QJsonObject obj = QJsonObject::fromVariantMap(layout);
    if (obj.value(QStringLiteral("sessions")).toObject().isEmpty()) {
        forgetTabLayout(tabId);
        return;
    }
    auto it = m_tabLayouts.constFind(tabId);
    if (it != m_tabLayouts.constEnd() && it.value() == obj) return;
    m_tabLayouts.insert(tabId, obj);
    sendTabLayout(tabId, obj);
}

void DaemonControlClient::forgetTabLayout(const QString& tabId) {
    if (!m_tabLayouts.remove(tabId)) return;
    sendTabLayout(tabId, QJsonObject{});
}

void DaemonControlClient::setApprovalMode(const QString& mode, const QString& sandboxMode, bool force) {
    if (!force && mode == m_approvalMode && sandboxMode == m_sandboxApprovalMode) return;
    m_approvalMode = mode;
    m_sandboxApprovalMode = sandboxMode;
    if (m_attached && DaemonPty::isRemoteMode()) {
        sendApprovalModeUpdate();
        if (hasCapability(QStringLiteral("multi_window"))) setHostApprovalMode(m_approvalMode, QString());
    } else if (m_everAttached) {
        // An explicit change while disconnected: a reconnecting WindowAttach
        // no longer changes the daemon's mode (Step 4b, last explicit change
        // wins), so send it as an explicit update once reattached.
        m_approvalModeDirty = true;
    }
}

void DaemonControlClient::sendApprovalModeUpdate() {
    m_approvalModeDirty = false;
    QJsonObject update{{QStringLiteral("kind"), QStringLiteral("approval_mode")}};
    if (!m_approvalMode.isEmpty()) update[QStringLiteral("mode")] = m_approvalMode;
    if (!m_sandboxApprovalMode.isEmpty()) update[QStringLiteral("sandboxMode")] = m_sandboxApprovalMode;
    sendWindowUpdate(update);
}

void DaemonControlClient::requestApprovalMode(const QString& mode) { emit approvalModeRequested(mode); }

void DaemonControlClient::setHostApprovalMode(const QString& mode, const QString& changedBy) {
    if (mode == m_hostApprovalMode) return;
    m_hostApprovalMode = mode;
    emit hostApprovalModeChanged(mode, changedBy);
}

void DaemonControlClient::afterAttach() {
    m_everAttached = true;
    // A restarted daemon, or one that missed updates while detached, gets
    // this window's tab layouts again.
    for (auto it = m_tabLayouts.cbegin(); it != m_tabLayouts.cend(); ++it) sendTabLayout(it.key(), it.value());
    const bool remote = DaemonPty::isRemoteMode();
    if (remote && m_approvalModeDirty) {
        sendApprovalModeUpdate();
        setHostApprovalMode(m_approvalMode, QString());
        return;
    }
    // The daemon owns the approval mode; a remote window shows what the host
    // actually enforces (Step 4b). Only a multi_window daemon reports it.
    // m_approvalMode stays this window's own choice, so an unrelated local
    // config change never re-sends it.
    if (remote && hasCapability(QStringLiteral("multi_window"))) {
        const QString hostMode = m_snapshot.value(QStringLiteral("approvalMode")).toString();
        if (!hostMode.isEmpty()) {
            setHostApprovalMode(hostMode, QString());
        }
    }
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
        if (obj.isEmpty()) return;
        if (obj.value(QStringLiteral("kind")).toString() == QLatin1String("window_displaced")) {
            const QJsonObject by = obj.value(QStringLiteral("by")).toObject();
            const QString label = by.value(QStringLiteral("label")).toString().trimmed();
            m_displaced = true;
            m_attached = false;
            m_displacedByLabel = label.isEmpty() ? QStringLiteral("another window") : label;
            m_displacedByRemote = by.value(QStringLiteral("remote")).toBool(false);
            m_displacedAtMs = qint64(obj.value(QStringLiteral("atMs")).toInteger(0));
            ++m_asyncGen;
            if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
            m_reconnectInFlight = false;
            if (m_reconnectTimer) {
                m_reconnectTimer->stop();
                m_reconnectTimer->deleteLater();
                m_reconnectTimer = nullptr;
            }
            emit stateEvent(obj);
            emit displaced(m_displacedByLabel, m_displacedByRemote, m_displacedAtMs);
            emit displacedChanged();
            return;
        }
        if (obj.value(QStringLiteral("kind")).toString() == QLatin1String("approval_mode")) {
            const QString mode = obj.value(QStringLiteral("mode")).toString();
            const QString sandbox = obj.value(QStringLiteral("sandboxMode")).toString();
            if (!mode.isEmpty() && DaemonPty::isRemoteMode()) {
                Q_UNUSED(sandbox);
                setHostApprovalMode(mode, obj.value(QStringLiteral("changedBy")).toString());
            }
        }
        emit stateEvent(obj);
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
        // Drain any frames received right before EOF (e.g. window_displaced)
        // before closing the socket so displaced state suppresses reconnect.
        drainBufferedFrames();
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
    if (m_detaching || m_displaced || !m_attached) return;
    m_attached = false;
    m_reconnectDeadline.start();
    m_reconnectBackoffMs = 30;
    if (RemoteTransport* rt = DaemonPty::remoteTransport()) {
        if (!m_remoteReconnectHooked) {
            m_remoteReconnectHooked = true;
            connect(rt, &RemoteTransport::connected, this, [this] {
                if (!m_detaching && !m_displaced && !m_attached) attemptReconnect();
            });
        }
        if (rt->isConnected()) {
            if (!m_reconnectTimer) {
                m_reconnectTimer = new QTimer(this);
                m_reconnectTimer->setSingleShot(true);
                connect(m_reconnectTimer, &QTimer::timeout, this, &DaemonControlClient::attemptReconnect);
            }
            m_reconnectTimer->start(m_reconnectBackoffMs);
        }
        return;
    }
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

void DaemonControlClient::startRestartAndReattach(int timeoutMs) {
    if (m_detaching || m_displaced || m_restarting) return;
    if (m_daemonSocketPath.isEmpty()) {
        m_lastError = QStringLiteral("no daemon socket path");
        QTimer::singleShot(0, this, [this] {
            if (!m_detaching) emit restartFinished(false);
        });
        return;
    }
    m_restarting = true;
    m_reconnectInFlight = false;
    if (m_reconnectTimer) m_reconnectTimer->stop();
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    const uint64_t gen = ++m_asyncGen;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_cancelFlag = cancel;

    const QString daemonSock = m_daemonSocketPath;
    const QString controlSock = m_controlSocketPath;
    const QString ctrlOverride = DaemonPty::controlSocketPathOverride();
    const QString bin = DaemonPty::daemonBinaryPath();
    const bool autoStart = DaemonPty::autoStartEnabled();
    const bool sessionAutoApprove = m_sessionAutoApprove;
    const QStringList windowEnv = QProcessEnvironment::systemEnvironment().toStringList();
    const QJsonObject initTasks = m_initialTasksProvider ? m_initialTasksProvider() : QJsonObject{};
    const QString token = m_windowToken;
    const QString label = m_windowLabel.isEmpty() ? defaultWindowLabel(DaemonPty::isRemoteMode()) : m_windowLabel;
    const QString approvalMode = m_approvalMode;
    const QString sandboxApprovalMode = m_sandboxApprovalMode;
    const bool multiAttach = m_multiAttach;

    auto* watcher = new QFutureWatcher<ControlAttachResult>(this);
    connect(watcher, &QFutureWatcher<ControlAttachResult>::finished, this, [this, watcher, gen] {
        watcher->deleteLater();
        m_restarting = false;
        ControlAttachResult res = watcher->result();
        if (m_detaching || m_displaced || gen != m_asyncGen) return;

        if (res.ok) {
            closeSocket();
            m_fd = res.fd.release();
            m_inbuf = std::move(res.inbuf);
            m_attached = true;
            m_ownsControlSocket = true;
            m_alreadyAttached = false;
            m_supportsTakeover = false;
            m_supportsMultiAttach = false;
            m_attachedWindow = QJsonObject{};
            m_timedOut = false;
            m_lastError.clear();
            if (!res.windowToken.isEmpty()) m_windowToken = res.windowToken;
            m_windowId = res.windowId;
            m_capabilities = std::move(res.capabilities);
            m_tools = std::move(res.tools);
            m_snapshot = std::move(res.snapshot);
            startAsyncIO();
            afterAttach();
            emit reattached(m_snapshot);
            emit restartFinished(true);
            return;
        }
        m_alreadyAttached = res.alreadyAttached;
        m_supportsTakeover = res.supportsTakeover;
        m_supportsMultiAttach = res.supportsMultiAttach;
        m_attachedWindow = std::move(res.attachedWindow);
        m_timedOut = res.timedOut;
        m_lastError = res.error;
        emit restartFinished(false);
    });
    watcher->setFuture(QtConcurrent::run([daemonSock, controlSock, ctrlOverride, bin, autoStart, sessionAutoApprove,
                                          windowEnv, initTasks, token, label, approvalMode, sandboxApprovalMode,
                                          multiAttach, timeoutMs, cancel]() -> ControlAttachResult {
        QString err;
        if (!DaemonPty::ensureDaemonRunningCancellable(daemonSock, ctrlOverride, bin, autoStart, &err, cancel.get())) {
            ControlAttachResult out;
            out.error = err.isEmpty() ? QStringLiteral("failed to restart cortlandd") : err;
            return out;
        }
        return performControlAttachWorker(daemonSock, controlSock, sessionAutoApprove, windowEnv, initTasks, token,
                                          label, /*takeover=*/false, multiAttach, approvalMode, sandboxApprovalMode,
                                          timeoutMs, cancel.get());
    }));
}

void DaemonControlClient::attemptReconnect() {
    if (m_detaching || m_displaced || m_reconnectInFlight || m_restarting) return;
    const bool remote = DaemonPty::isRemoteMode();
    if (remote && !DaemonPty::remoteTransport()->isConnected()) return;
    m_reconnectInFlight = true;
    if (m_cancelFlag) m_cancelFlag->store(true, std::memory_order_relaxed);
    const uint64_t gen = ++m_asyncGen;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_cancelFlag = cancel;

    const QString daemonSock = m_daemonSocketPath;
    const QString controlSock = m_controlSocketPath;
    const bool sessionAutoApprove = m_sessionAutoApprove;
    const QStringList windowEnv = QProcessEnvironment::systemEnvironment().toStringList();
    const QJsonObject initTasks = m_initialTasksProvider ? m_initialTasksProvider() : QJsonObject{};
    const QString token = m_windowToken;
    const QString label = m_windowLabel.isEmpty() ? defaultWindowLabel(remote) : m_windowLabel;
    const QString approvalMode = m_approvalMode;
    const QString sandboxApprovalMode = m_sandboxApprovalMode;
    const bool multiAttach = m_multiAttach;

    auto* watcher = new QFutureWatcher<ControlAttachResult>(this);
    connect(watcher, &QFutureWatcher<ControlAttachResult>::finished, this, [this, watcher, gen, remote] {
        watcher->deleteLater();
        m_reconnectInFlight = false;
        ControlAttachResult res = watcher->result();
        if (m_detaching || m_displaced || gen != m_asyncGen) return;

        if (res.ok) {
            closeSocket();
            m_fd = res.fd.release();
            m_inbuf = std::move(res.inbuf);
            m_attached = true;
            m_ownsControlSocket = true;
            m_alreadyAttached = false;
            m_supportsTakeover = false;
            m_supportsMultiAttach = false;
            m_attachedWindow = QJsonObject{};
            m_timedOut = false;
            m_lastError.clear();
            if (!res.windowToken.isEmpty()) m_windowToken = res.windowToken;
            m_windowId = res.windowId;
            m_capabilities = std::move(res.capabilities);
            m_tools = std::move(res.tools);
            m_snapshot = std::move(res.snapshot);
            startAsyncIO();
            afterAttach();
            if (m_reconnectTimer) {
                m_reconnectTimer->stop();
                m_reconnectTimer->deleteLater();
                m_reconnectTimer = nullptr;
            }
            emit reattached(m_snapshot);
            return;
        }
        m_alreadyAttached = res.alreadyAttached;
        m_supportsTakeover = res.supportsTakeover;
        m_supportsMultiAttach = res.supportsMultiAttach;
        m_attachedWindow = std::move(res.attachedWindow);
        m_timedOut = res.timedOut;
        m_lastError = res.error;
        if (m_alreadyAttached) {
            if (m_reconnectTimer) {
                m_reconnectTimer->stop();
                m_reconnectTimer->deleteLater();
                m_reconnectTimer = nullptr;
            }
            emit disconnected();
            return;
        }
        if (remote) {
            if (DaemonPty::remoteTransport() && DaemonPty::remoteTransport()->isConnected()) {
                m_reconnectBackoffMs = std::min(1000, m_reconnectBackoffMs * 2);
                if (!m_reconnectTimer) {
                    m_reconnectTimer = new QTimer(this);
                    m_reconnectTimer->setSingleShot(true);
                    connect(m_reconnectTimer, &QTimer::timeout, this, &DaemonControlClient::attemptReconnect);
                }
                m_reconnectTimer->start(m_reconnectBackoffMs);
            }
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
    });
    watcher->setFuture(QtConcurrent::run([daemonSock, controlSock, sessionAutoApprove, windowEnv, initTasks, token,
                                          label, approvalMode, sandboxApprovalMode, multiAttach, remote,
                                          cancel]() -> ControlAttachResult {
        return performControlAttachWorker(daemonSock, controlSock, sessionAutoApprove, windowEnv, initTasks, token,
                                          label, /*takeover=*/false, multiAttach, approvalMode, sandboxApprovalMode,
                                          remote ? 2000 : 500, cancel.get());
    }));
}

void DaemonControlClient::setChecksAllForTesting(bool on) { g_checksAllForTesting = on; }
