#include "daemonserver.h"

#include "agentmail.h"
#include "shellintegration.h"

#include "agentstate.h"
#include "approvals.h"
#include "config.h"
#include "gitguard.h"
#include "keptproof.h"
#include "panelaunch.h"
#include "panenames.h"
#include "proofdir.h"
#include "ptyprocess.h"
#include "queuecandidate.h"
#include "riskalarm.h"
#include "agysandbox.h"
#include "groksandbox.h"
#include "codexsandbox.h"
#include "sandboxsessions.h"
#include "turncoordinator.h"
#include "verify.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSocketNotifier>
#include <QScopeGuard>
#include <QTimeZone>
#include <QUuid>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace cortlandd {
namespace {

// A socket path is stale only when nothing answers it at all. A full backlog
// (EAGAIN), a slow accept or any other error means a daemon may still own it,
// and unlinking it would cut that daemon off from every new client.
bool isSocketStale(const QString& path) {
    const QByteArray encoded = QFile::encodeName(path);
    sockaddr_un addr{};
    if (encoded.size() >= qsizetype(sizeof(addr.sun_path))) return false;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
    const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    const int err = errno;
    ::close(fd);
    return rc < 0 && (err == ECONNREFUSED || err == ENOENT);
}

// The socket directory must be ours alone: not a symlink, owned by this uid,
// and writable by nobody else (or anyone could unlink and rebind the socket).
// A directory we create here gets 0700; an existing one is never chmodded,
// so a socket placed straight in /tmp is refused instead of loosening /tmp.
bool ensurePrivateSocketDir(const QString& dir, QString& error) {
    const QByteArray encoded = QFile::encodeName(dir);
    struct stat st {};
    const bool existed = ::lstat(encoded.constData(), &st) == 0;
    if (!existed) {
        if (!QDir().mkpath(dir)) {
            error = QStringLiteral("cannot create socket directory: %1").arg(dir);
            return false;
        }
        if (::chmod(encoded.constData(), 0700) != 0) {
            error = QStringLiteral("cannot chmod socket directory %1: %2")
                        .arg(dir, QString::fromLocal8Bit(std::strerror(errno)));
            return false;
        }
        if (::lstat(encoded.constData(), &st) != 0) {
            error = QStringLiteral("cannot stat socket directory: %1").arg(dir);
            return false;
        }
    }
    if (S_ISLNK(st.st_mode)) {
        error = QStringLiteral("refusing socket directory %1: it is a symlink").arg(dir);
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        error = QStringLiteral("refusing socket directory %1: not a directory").arg(dir);
        return false;
    }
    if (st.st_uid != ::geteuid()) {
        error = QStringLiteral("refusing socket directory %1: owned by uid %2, not %3")
                    .arg(dir)
                    .arg(quint64(st.st_uid))
                    .arg(quint64(::geteuid()));
        return false;
    }
    if (st.st_mode & (S_IWGRP | S_IWOTH)) {
        error = QStringLiteral("refusing socket directory %1: writable by other users (mode %2)")
                    .arg(dir)
                    .arg(QString::number(st.st_mode & 07777, 8));
        return false;
    }
    return true;
}

// Holds an exclusive flock on <socket>.lock so two daemons starting at once
// cannot both decide the socket is stale, unlink it, and bind.
class SocketPathLock {
public:
    explicit SocketPathLock(const QString& socketPath) {
        const QByteArray lockPath = QFile::encodeName(socketPath + QStringLiteral(".lock"));
        m_fd = ::open(lockPath.constData(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (m_fd >= 0) {
            while (::flock(m_fd, LOCK_EX) < 0 && errno == EINTR) {}
        }
    }
    ~SocketPathLock() {
        if (m_fd >= 0) ::close(m_fd);  // releases the flock
    }
    SocketPathLock(const SocketPathLock&) = delete;
    SocketPathLock& operator=(const SocketPathLock&) = delete;

private:
    int m_fd = -1;
};

// Binds and listens on `path` (which must not exist). Returns the fd or -1.
int bindListeningSocket(const QString& path, QString& error) {
    const QByteArray encoded = QFile::encodeName(path);
    sockaddr_un addr{};
    if (encoded.size() >= qsizetype(sizeof(addr.sun_path))) {
        error = QStringLiteral("socket path exceeds AF_UNIX limit (%1 bytes)").arg(encoded.size());
        return -1;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = QStringLiteral("socket() failed: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        return -1;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));

    const mode_t oldMask = ::umask(0077);
    const int bindRc = ::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    const int bindErr = errno;
    ::umask(oldMask);
    if (bindRc < 0) {
        ::close(fd);
        error = QStringLiteral("bind(%1) failed: %2").arg(path, QString::fromLocal8Bit(std::strerror(bindErr)));
        return -1;
    }
    ::chmod(encoded.constData(), 0600);

    if (::listen(fd, 64) < 0) {
        const int listenErr = errno;
        ::close(fd);
        ::unlink(encoded.constData());
        error = QStringLiteral("listen() failed: %1").arg(QString::fromLocal8Bit(std::strerror(listenErr)));
        return -1;
    }
    return fd;
}

} // namespace

// --- DaemonClient ------------------------------------------------------------

DaemonClient::DaemonClient(int fd, DaemonServer* server) : QObject(server), m_fd(fd) {
    fcntl(m_fd, F_SETFD, fcntl(m_fd, F_GETFD) | FD_CLOEXEC);
    fcntl(m_fd, F_SETFL, fcntl(m_fd, F_GETFL) | O_NONBLOCK);
    m_readNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_readNotifier, &QSocketNotifier::activated, this, &DaemonClient::onReadable);
    m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
    m_writeNotifier->setEnabled(false);
    connect(m_writeNotifier, &QSocketNotifier::activated, this, &DaemonClient::onWritable);
}

DaemonClient::~DaemonClient() { closeNow(); }

void DaemonClient::sendFrame(FrameType type, const QByteArray& payload) {
    sendRaw(encodeFrame(type, payload));
}

void DaemonClient::sendJson(FrameType type, const QJsonObject& obj) {
    sendRaw(encodeJsonFrame(type, obj));
}

void DaemonClient::sendRaw(const QByteArray& encoded) {
    if (m_fd < 0 || encoded.isEmpty()) return;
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
            closeNow();
            return;
        }
        if (written == encoded.size()) {
            if (m_closing) closeNow();
            return;
        }
        m_outbox.append(encoded.constData() + written, encoded.size() - written);
        m_writeNotifier->setEnabled(true);
        return;
    }
    if (pending + encoded.size() > kMaxOutbox) {
        closeNow();
        return;
    }
    m_outbox.append(encoded);
    m_writeNotifier->setEnabled(true);
}

void DaemonClient::closeWhenFlushed() {
    m_closing = true;
    if (m_outbox.size() - m_outboxOffset == 0) closeNow();
}

void DaemonClient::flushSync(int timeoutMs) {
    if (m_fd < 0) return;
    const qsizetype left = m_outbox.size() - m_outboxOffset;
    if (left > 0) {
        writeAllFd(m_fd, m_outbox.constData() + m_outboxOffset, left, timeoutMs);
        m_outbox.clear();
        m_outboxOffset = 0;
    }
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
}

void DaemonClient::detachForRawIO() {
    if (m_readNotifier) m_readNotifier->setEnabled(false);
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
}

void DaemonClient::closeNow() {
    if (m_fd < 0) return;
    if (m_readNotifier) m_readNotifier->setEnabled(false);
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    delete m_readNotifier;
    delete m_writeNotifier;
    m_readNotifier = nullptr;
    m_writeNotifier = nullptr;
    ::close(m_fd);
    m_fd = -1;
    m_outbox.clear();
    m_outboxOffset = 0;
    emit disconnected(this);
}

void DaemonClient::onReadable() {
    char buf[65536];
    bool hungUp = false;
    while (m_fd >= 0) {
        const ssize_t n = ::recv(m_fd, buf, sizeof buf, 0);
        if (n > 0) {
            m_inbuf.append(buf, n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        hungUp = true;
        break;
    }
    // The frames that came before a hang-up still count: a window closing a
    // pane sends Kill and closes its socket, often before reading the Ack, so
    // the Kill and the hang-up can arrive in one read. Dropping it left the
    // closed pane's shell running, detached.
    auto hangUp = qScopeGuard([&] {
        if (hungUp) closeNow();
    });
    while (m_fd >= 0) {
        Frame frame;
        const DecodeResult res = decodeFrame(m_inbuf, frame);
        if (res == DecodeResult::NeedMore) break;
        if (res == DecodeResult::Invalid) {
            sendFrame(FrameType::Error, QByteArrayLiteral("invalid frame"));
            closeWhenFlushed();
            return;
        }
        emit frameReceived(this, std::move(frame));
    }
}

void DaemonClient::onWritable() { flush(); }

void DaemonClient::flush() {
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
        closeNow();
        return;
    }
    m_outbox.clear();
    m_outboxOffset = 0;
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    if (m_closing) closeNow();
}

// --- DaemonSession -----------------------------------------------------------

DaemonSession::DaemonSession(qsizetype replayCap) : agent(new AgentStateDetector()), replay(replayCap) {
    // For its watch on a `gated` agent's screen: the windows' detectors only
    // follow this one.
    agent->setScreenReader([this] { return promptScreen.readVisible(replay, totalOutputBytes, lastCols, lastRows); });
}

DaemonSession::~DaemonSession() {
    if (pty) {
        pty->disconnect();
        delete pty;
        pty = nullptr;
    }
    if (agent) {
        agent->disconnect();
        delete agent;
        agent = nullptr;
    }
}

PtyAttachment* DaemonSession::findAttachment(DaemonClient* client) {
    for (PtyAttachment& a : attachments) {
        if (a.client == client) return &a;
    }
    return nullptr;
}

const PtyAttachment* DaemonSession::findAttachmentConst(DaemonClient* client) const {
    for (const PtyAttachment& a : attachments) {
        if (a.client == client) return &a;
    }
    return nullptr;
}

PtyAttachment* DaemonSession::findAttachmentByWindow(const QString& windowToken) {
    if (windowToken.isEmpty()) return nullptr;
    for (PtyAttachment& a : attachments) {
        if (a.windowToken == windowToken) return &a;
    }
    return nullptr;
}

const PtyAttachment* DaemonSession::findAttachmentByWindowConst(const QString& windowToken) const {
    if (windowToken.isEmpty()) return nullptr;
    for (const PtyAttachment& a : attachments) {
        if (a.windowToken == windowToken) return &a;
    }
    return nullptr;
}

bool DaemonSession::removeAttachment(DaemonClient* client) {
    for (int i = attachments.size() - 1; i >= 0; --i) {
        if (attachments[i].client == client) {
            attachments.removeAt(i);
            return true;
        }
    }
    return false;
}

QString DaemonSession::paneId() const {
    const QString p = meta.value(QStringLiteral("paneId")).toString().trimmed();
    return p.isEmpty() ? id : p;
}

QString DaemonSession::tabId() const { return meta.value(QStringLiteral("tabId")).toString().trimmed(); }

QString DaemonSession::tabTitle() const {
    const QString tt = meta.value(QStringLiteral("tabTitle")).toString();
    if (!tt.isEmpty()) return tt;
    return meta.value(QStringLiteral("title")).toString();
}

QString DaemonSession::name() const {
    // One named before some names were reserved, or by an older window.
    return panenames::unlessReserved(meta.value(QStringLiteral("name")).toString());
}

QString DaemonSession::currentCwd() const {
    QString cwd;
    if (!exited && pty) cwd = pty->foregroundWorkingDirectory();
    if (cwd.isEmpty()) cwd = meta.value(QStringLiteral("cwd")).toString();
    if (cwd.isEmpty()) cwd = spawnCwd;
    return cwd;
}

bool DaemonSession::isWorker() const { return !meta.value(QStringLiteral("argv")).toArray().isEmpty(); }

QStringList DaemonSession::launchArgv() const {
    QStringList argv;
    for (const QJsonValue& v : meta.value(QStringLiteral("argv")).toArray()) argv << v.toString();
    return argv;
}

bool DaemonSession::startedFix(const QString& unit) const {
    QStringList argv = launchArgv();
    // The window runs a command line this way (terminalview.cpp).
    if (const QString line = meta.value(QStringLiteral("command")).toString(); argv.isEmpty() && !line.isEmpty())
        argv = {QStringLiteral("/bin/sh"), QStringLiteral("-c"), line};
    return queue::startsFix(argv, unit);
}

QString DaemonSession::repoRoot() const { return meta.value(QStringLiteral("repoRoot")).toString(); }

bool DaemonSession::acceptsMessages() const {
    if (exited || !pty) return false;
    return ptyutil::isProcessBusy(pty->pid(), pty->foregroundPgrp(), isWorker());
}

bool DaemonSession::runsAgent() const {
    // Ready from the text alone may be a prompt (the folder-trust one, whose
    // default answer exits): mail waits for a hook rather than answer it.
    return agent && agent->state() != AgentStateDetector::Idle && !agent->heuristicReady() && acceptsMessages();
}

bool DaemonSession::holdsAgent() const {
    if (!acceptsMessages()) return false;
    return (agent && agent->state() != AgentStateDetector::Idle) ||
           !keptproof::agentName(logPath, pty->foregroundProcessName(), launchArgv()).isEmpty() ||
           !keptproof::agentName({}, ptyutil::scriptNameForPgrp(pty->foregroundPgrp()), {}).isEmpty();
}

bool DaemonSession::isSandboxed() const { return meta.value(QStringLiteral("sandbox")).toBool(false); }

bool DaemonSession::sandboxAllowNetwork() const {
    return meta.value(QStringLiteral("sandboxAllowNetwork")).toBool(true);
}

std::optional<QStringList> DaemonSession::sandboxHosts() const {
    if (!isSandboxed() || !sandboxAllowNetwork() || !meta.contains(QStringLiteral("sandboxHosts"))) return std::nullopt;
    return meta.value(QStringLiteral("sandboxHosts")).toVariant().toStringList();
}

bool DaemonSession::openProxy(QString* error) {
    const auto hosts = sandboxHosts();
    if (!hosts) return true;
    QString why;
    const QString path = meta.value(QStringLiteral("sandboxProxySocket")).toString();
    if (path.isEmpty()) why = QStringLiteral("it has no socket path");
    else proxy = SandboxProxy::open(path, *hosts, &why);
    if (proxy) {
        proxy->watch(
            [this](const QString& host, quint16 port) {
                if (!refusedHosts.add(host, port)) return;
                networkTurn.refused(refusedHosts.hosts().first().entry());
                if (onHostRefused) onHostRefused();
            },
            [this] { networkTurn.received(); });
        return true;
    }
    if (error) *error = QStringLiteral("the proxy for its allow_hosts couldn't start: %1").arg(why);
    return false;
}

void DaemonSession::agentToken(const QString& token) {
    if (!agent) return;
    AgentStateDetector::State s;
    if (AgentStateDetector::stateForToken(token, s) && s == AgentStateDetector::Working) networkTurn.agentBusy();
    leavePrompt();
    agent->handleToken(token);
}

void DaemonSession::agentActivity(const QJsonObject& activity) {
    leavePrompt();
    waitsAtPrompt = activity.value(QStringLiteral("event")).toString() == QLatin1String("wait") &&
                    activity.value(QStringLiteral("at_prompt")).toBool() && agent &&
                    agent->state() == AgentStateDetector::Working;
}

void DaemonSession::leavePrompt() {
    ++reports;
    // Whatever it does now may have begun with mail left in its box.
    if (waitsAtPrompt) inputBox.turnBegan();
    waitsAtPrompt = false;
}

void DaemonSession::closeProxy() {
    if (proxy) proxy->removeFolderToo();
    proxy.reset();
}

QString DaemonSession::sandboxRoot() const { return meta.value(QStringLiteral("sandboxRoot")).toString(); }

QString DaemonSession::proofDir() const { return meta.value(QStringLiteral("proofDir")).toString(); }

bool DaemonSession::sandboxGitConfigProtected() const {
    return meta.value(QStringLiteral("sandboxGitConfigProtected")).toBool(false);
}

QJsonObject DaemonSession::agentStateJson() const {
    QJsonObject obj;
    if (agent) {
        obj[QStringLiteral("state")] = agent->stateName();
        obj[QStringLiteral("changedAtMs")] = agent->changedAt().toMSecsSinceEpoch();
        obj[QStringLiteral("hookAuthoritative")] = agent->hookAuthoritative();
    } else {
        obj[QStringLiteral("state")] = QStringLiteral("idle");
        obj[QStringLiteral("changedAtMs")] = createdAtMs;
        obj[QStringLiteral("hookAuthoritative")] = false;
    }
    obj[QStringLiteral("staleHelper")] = staleHelper;
    // Survives a takeover: mail must not land on text nobody sent.
    if (inputBox.draft()) obj[QStringLiteral("inputDraft")] = true;
    if (!name().isEmpty()) obj[QStringLiteral("name")] = name();
    if (!tabId().isEmpty()) obj[QStringLiteral("tabId")] = tabId();
    if (!tabTitle().isEmpty()) obj[QStringLiteral("tabTitle")] = tabTitle();
    if (!logPath.isEmpty()) obj[QStringLiteral("logPath")] = logPath;
    if (!proofAgent.isEmpty()) obj[QStringLiteral("proofAgent")] = proofAgent;
    if (!telemetry.isEmpty()) obj[QStringLiteral("telemetry")] = QJsonObject::fromVariantMap(telemetry);
    if (!refusedHosts.isEmpty()) obj[QStringLiteral("refusedHosts")] = refusedHosts.toJson();
    return obj;
}

void DaemonSession::applyAgentStateJson(const QJsonObject& obj) {
    if (obj.isEmpty()) return;
    if (agent) {
        AgentStateDetector::State s = AgentStateDetector::Idle;
        if (AgentStateDetector::stateFromName(obj.value(QStringLiteral("state")).toString(), s)) {
            const qint64 ms = qint64(obj.value(QStringLiteral("changedAtMs")).toInteger(0));
            const QDateTime at = ms > 0 ? QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::utc())
                                        : QDateTime::currentDateTimeUtc();
            agent->restoreState(s, at, obj.value(QStringLiteral("hookAuthoritative")).toBool(false));
        }
    }
    staleHelper = obj.value(QStringLiteral("staleHelper")).toBool(false);
    if (obj.value(QStringLiteral("inputDraft")).toBool()) {
        // It may be mail nobody confirmed; nothing else, only if it says so.
        inputBox.setUnknown();
        const QJsonObject only = obj.value(QStringLiteral("inputOnlyMail")).toObject();
        inputBox.mailTyped(!only.isEmpty());
        if (only.value(QStringLiteral("entered")).toBool()) inputBox.entered();
        leftover = {only.value(QStringLiteral("question")).toBool(), only.value(QStringLiteral("tried")).toBool(),
                    quint64(only.value(QStringLiteral("outputAt")).toInteger(0))};
    }
    waitsAtPrompt = obj.value(QStringLiteral("waitsAtPrompt")).toBool() && agent && agent->state() == AgentStateDetector::Working;
    if (obj.contains(QStringLiteral("name"))) meta[QStringLiteral("name")] = obj.value(QStringLiteral("name")).toString();
    if (obj.contains(QStringLiteral("tabId"))) meta[QStringLiteral("tabId")] = obj.value(QStringLiteral("tabId")).toString();
    if (obj.contains(QStringLiteral("tabTitle")))
        meta[QStringLiteral("tabTitle")] = obj.value(QStringLiteral("tabTitle")).toString();
    if (obj.contains(QStringLiteral("logPath"))) logPath = obj.value(QStringLiteral("logPath")).toString();
    proofAgent = obj.value(QStringLiteral("proofAgent")).toString();
    if (obj.value(QStringLiteral("telemetry")).isObject())
        telemetry = obj.value(QStringLiteral("telemetry")).toObject().toVariantMap();
    refusedHosts = RefusedHosts::fromJson(obj.value(QStringLiteral("refusedHosts")).toObject());
    // What this turn has seen so far isn't known: only a network error on its
    // screen can say a refusal stopped it.
    networkTurn.restart(true);
}

// --- DaemonServer ------------------------------------------------------------

DaemonServer::DaemonServer(const QString& socketPath, int idleTimeoutMs, qsizetype defaultReplayCapacity,
                           int exitedRetentionMs, int maxRetainedExited, QObject* parent,
                           const QString& controlSocketPath, const QString& configPath, bool remoteManaged)
    : QObject(parent),
      m_socketPath(socketPath.isEmpty() ? defaultSocketPath() : socketPath),
      m_controlSocketPath(controlSocketPath),
      m_sandboxControlSocketPath(cortlandd::sandboxControlSocketPath(controlSocketPath)),
      m_configPath(configPath),
      m_remoteManaged(remoteManaged),
      m_idleTimeoutMs(std::max(0, idleTimeoutMs)),
      m_defaultReplayCapacity(std::max<qsizetype>(0, defaultReplayCapacity)),
      m_exitedRetentionMs(std::max(0, exitedRetentionMs)),
      m_maxRetainedExited(std::max(0, maxRetainedExited)),
      m_fsPool(this),
      m_idleTimer(this),
      m_exitedPruneTimer(this),
      m_taskSaveTimer(this) {
    m_taskSaveTimer.setSingleShot(true);
    m_taskSaveTimer.setInterval(250);
    connect(&m_taskSaveTimer, &QTimer::timeout, this, &DaemonServer::flushDirtyTasks);
    m_idleTimer.setSingleShot(true);
    connect(&m_idleTimer, &QTimer::timeout, this, [this] {
        const bool hasApprovals = m_approvalDesk && m_approvalDesk->count() > 0;
        if (m_sessions.isEmpty() && m_clients.isEmpty() && !hasApprovals && checksIdle()) emit idleTimeout();
    });
    m_exitedPruneTimer.setSingleShot(true);
    connect(&m_exitedPruneTimer, &QTimer::timeout, this, &DaemonServer::pruneExitedSessions);
    // First a minute in: a takeover has its panes by then, so none of theirs
    // is taken for an old one.
    m_proofDirTimer.setInterval(60 * 1000);
    connect(&m_proofDirTimer, &QTimer::timeout, this, [this] {
        m_proofDirTimer.setInterval(60 * 60 * 1000);
        tidyProofDirs();
    });
    m_proofDirTimer.start();
    // Of the panes that ended while no cortlandd ran, and the login's copies.
    // Whether a sandbox runs that an agent was used in, by codexsandbox::used or the like.
    const auto neededBy = [this](bool (*used)(const QString&, const QString&)) {
        return [this, used] {
            return std::any_of(m_sessions.cbegin(), m_sessions.cend(), [used](const DaemonSession* s) {
                return s->isSandboxed() && !s->exited && used(panelaunch::sandboxAgentsBase(), s->sandboxRoot());
            });
        };
    };
    const auto windowEnvironment = [this] {
        if (m_windowEnv.isEmpty()) return QProcessEnvironment::systemEnvironment();
        QProcessEnvironment env;
        for (const QString& e : std::as_const(m_windowEnv))
            env.insert(e.section(QLatin1Char('='), 0, 0), e.section(QLatin1Char('='), 1));
        return env;
    };
    m_codexLogin = new CodexLogin(panelaunch::sandboxAgentsBase(), QDir::homePath(), neededBy(&codexsandbox::used), windowEnvironment, this);
    m_grokLogin = new GrokLogin(panelaunch::sandboxAgentsBase(), QDir::homePath(), neededBy(&groksandbox::used), windowEnvironment, this);
    for (LoginRenewal* login : std::initializer_list<LoginRenewal*>{m_codexLogin, m_grokLogin})
        connect(login, &LoginRenewal::log, this, [](const QString& m) { logMessage(QStringLiteral("cortlandd"), m); });
    // agy's: at once, for what a crash left; then the login when its folder
    // changes, and both every minute.
    const auto refreshAgy = [this] {
        const QString base = panelaunch::sandboxAgentsBase(), home = QDir::homePath();
        agysandbox::syncLogins(base, home);
        agysandbox::refresh(base, home);
        const QString folder = QFileInfo(home + QStringLiteral("/.gemini/antigravity-cli")).canonicalFilePath();
        if (!folder.isEmpty() && !m_agyWatcher.directories().contains(folder)) m_agyWatcher.addPath(folder);
    };
    connect(&m_agyTimer, &QTimer::timeout, this, refreshAgy);
    m_agyTimer.start(60 * 1000);
    m_agySettle.setSingleShot(true);
    m_agySettle.setInterval(200);
    connect(&m_agySettle, &QTimer::timeout, this,
            [] { agysandbox::syncLogins(panelaunch::sandboxAgentsBase(), QDir::homePath()); });
    connect(&m_agyWatcher, &QFileSystemWatcher::directoryChanged, this, [this] {
        if (!m_agySettle.isActive()) m_agySettle.start();
    });
    QTimer::singleShot(0, this, refreshAgy);
    m_fsPool.setMaxThreadCount(4);
    initStateSubsystem();
}

DaemonServer::~DaemonServer() {
    cleanupAllFs();
    close();
}

bool DaemonServer::listen() {
    if (m_listenFd >= 0) return true;
    const QString parentDir = QFileInfo(m_socketPath).absolutePath();
    if (!ensurePrivateSocketDir(parentDir, m_lastError)) return false;

    const QByteArray encoded = QFile::encodeName(m_socketPath);
    sockaddr_un addr{};
    if (encoded.size() >= qsizetype(sizeof(addr.sun_path))) {
        m_lastError = QStringLiteral("socket path exceeds AF_UNIX limit (%1 bytes)").arg(encoded.size());
        return false;
    }

    int fd = -1;
    {
        const SocketPathLock lock(m_socketPath);
        struct stat st {};
        if (::lstat(encoded.constData(), &st) == 0) {
            if (!isSocketStale(m_socketPath)) {
                m_lastError = QStringLiteral("cortlandd is already listening on %1").arg(m_socketPath);
                return false;
            }
            ::unlink(encoded.constData());
        }
        fd = bindListeningSocket(m_socketPath, m_lastError);
    }
    if (fd < 0) return false;
    return finishListen(fd);
}

bool DaemonServer::finishListen(int fd) {
    m_listenFd = fd;
    m_acceptNotifier = new QSocketNotifier(m_listenFd, QSocketNotifier::Read, this);
    connect(m_acceptNotifier, &QSocketNotifier::activated, this, &DaemonServer::onAccept);
    if (!m_controlSocketPath.isEmpty() && !startControlSockets()) {
        logMessage(QStringLiteral("cortlandd"), QStringLiteral("warning: control socket failed: %1").arg(m_lastError));
    }
    updateIdleTimer();
    // Once a takeover has its panes.
    QTimer::singleShot(0, this, &DaemonServer::queueRecoverNewLeads);
    logMessage(QStringLiteral("cortlandd"),
               QStringLiteral("listening on %1 (proto v%2, build %3)")
                   .arg(m_socketPath)
                   .arg(m_protocolVersion)
                   .arg(m_buildId));
    return true;
}

// After a takeover that could not bind the socket path, the adopted sessions
// stay alive here and the daemon keeps trying until the path frees up.
void DaemonServer::retryListenLater() {
    QTimer::singleShot(500, this, [this] {
        if (m_listenFd >= 0) return;
        if (!listen()) retryListenLater();
    });
}

bool DaemonServer::takeoverAndListen() {
    m_takeoverNoOp = false;
    const QString parentDir = QFileInfo(m_socketPath).absolutePath();
    if (!ensurePrivateSocketDir(parentDir, m_lastError)) return false;
    const QByteArray encoded = QFile::encodeName(m_socketPath);
    sockaddr_un addr{};
    if (encoded.size() >= qsizetype(sizeof(addr.sun_path))) {
        m_lastError = QStringLiteral("socket path exceeds AF_UNIX limit (%1 bytes)").arg(encoded.size());
        return false;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        m_lastError = QStringLiteral("socket() failed: %1").arg(QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int err = errno;
        ::close(fd);
        if (err == ENOENT || err == ECONNREFUSED) {
            // No live daemon at socket path: proceed with normal listen().
            return listen();
        }
        m_lastError = QStringLiteral("takeover connect(%1) failed: %2")
                          .arg(m_socketPath, QString::fromLocal8Bit(std::strerror(err)));
        logMessage(QStringLiteral("cortlandd"), m_lastError);
        return false;
    }
    if (!peerUidMatches(fd)) {
        ::close(fd);
        m_lastError = QStringLiteral("takeover refused: %1 is served by another user").arg(m_socketPath);
        logMessage(QStringLiteral("cortlandd"), m_lastError);
        return false;
    }

    struct StagedSession {
        QString id;
        pid_t pid = -1;
        int masterFd = -1;
        int pidfd = -1;
        bool exited = false;
        int exitCode = -1;
        qint64 exitedAtMs = 0;
        qint64 createdAtMs = 0;
        QString spawnCwd;
        QJsonObject meta;
        QJsonObject agentState;
        int lastCols = 80;
        int lastRows = 24;
        int lastPixelWidth = 0;
        int lastPixelHeight = 0;
        qsizetype replayCapacity = kDefaultReplayCapacity;
        quint64 totalOutputBytes = 0;
        pid_t initialPid = 0;
        QString sizeOwnerWindowToken;
        bool paneless = false;
        QByteArray replayData;
    };
    QList<StagedSession> staged;
    QJsonObject stagedHandoffState;
    auto closeStagedFds = [&staged] {
        for (StagedSession& st : staged) {
            if (st.masterFd >= 0) {
                ::close(st.masterFd);
                st.masterFd = -1;
            }
            if (st.pidfd >= 0) {
                ::close(st.pidfd);
                st.pidfd = -1;
            }
        }
    };

    // The new listener is bound at a private temp path before the commit and
    // renamed over the real path once the old daemon lets go, so the swap is
    // atomic and a failure to bind is found while the old daemon still owns
    // every session.
    const QString tempSocketPath =
        QDir(parentDir).filePath(QStringLiteral(".takeover-%1.sock").arg(quint64(::getpid())));
    const QByteArray tempEncoded = QFile::encodeName(tempSocketPath);
    int tempListenFd = -1;
    auto dropTempListener = [&] {
        if (tempListenFd >= 0) {
            ::close(tempListenFd);
            tempListenFd = -1;
            ::unlink(tempEncoded.constData());
        }
    };

    auto fail = [&](const QString& reason) -> bool {
        m_lastError = reason;
        logMessage(QStringLiteral("cortlandd"), QStringLiteral("takeover failed: %1").arg(reason));
        ::close(fd);
        closeStagedFds();
        dropTempListener();
        return false;
    };

    // 1. Handshake
    const QByteArray hello = encodeHello(m_protocolVersion);
    if (!writeAllFd(fd, hello.constData(), hello.size(), 3000)) return fail(QStringLiteral("failed to send Hello"));
    Frame ack;
    if (!readFrameExactFd(fd, ack, 3000) || ack.type != FrameType::HelloAck)
        return fail(QStringLiteral("did not receive HelloAck"));
    uint32_t oldVersion = 0;
    bool ok = false;
    QString hsErr, oldBuildId;
    if (!decodeHelloAck(ack.payload, oldVersion, ok, hsErr, &oldBuildId))
        return fail(QStringLiteral("malformed HelloAck"));
    if (!ok || oldVersion < 2) {
        return fail(QStringLiteral("cannot take over legacy cortlandd v%1 (%2)")
                        .arg(oldVersion)
                        .arg(hsErr.isEmpty() ? QStringLiteral("no handoff support") : hsErr));
    }
    if (!oldBuildId.isEmpty() && oldBuildId == m_buildId) {
        logMessage(QStringLiteral("cortlandd"),
                   QStringLiteral("takeover no-op: daemon on %1 already running build %2")
                       .arg(m_socketPath, m_buildId));
        ::close(fd);
        m_takeoverNoOp = true;
        return true;
    }

    logMessage(QStringLiteral("cortlandd"),
               QStringLiteral("requesting handoff from build %1 -> %2 on %3")
                   .arg(oldBuildId, m_buildId, m_socketPath));

    // 2. Request handoff
    const QByteArray req = encodeJsonFrame(FrameType::HandoffRequest, {{QStringLiteral("buildId"), m_buildId}});
    if (!writeAllFd(fd, req.constData(), req.size(), 3000)) return fail(QStringLiteral("failed to send HandoffRequest"));

    Frame begin;
    if (!readFrameExactFd(fd, begin, 5000) || begin.type != FrameType::HandoffBegin)
        return fail(QStringLiteral("did not receive HandoffBegin"));
    const QJsonObject beginObj = QJsonDocument::fromJson(begin.payload).object();
    if (!beginObj.value(QStringLiteral("ok")).toBool(false))
        return fail(beginObj.value(QStringLiteral("error")).toString(QStringLiteral("handoff rejected")));
    const int expectedSessions = beginObj.value(QStringLiteral("sessionCount")).toInt(0);

    // 3. Receive each session's metadata, fds (SCM_RIGHTS), and replay buffer
    staged.reserve(expectedSessions);
    for (int i = 0; i < expectedSessions; ++i) {
        Frame sFrame;
        if (!readFrameExactFd(fd, sFrame, 5000) || sFrame.type != FrameType::HandoffSession)
            return fail(QStringLiteral("expected HandoffSession #%1").arg(i));
        const QJsonObject sObj = QJsonDocument::fromJson(sFrame.payload).object();
        StagedSession st;
        st.id = sObj.value(QStringLiteral("sessionId")).toString();
        if (st.id.isEmpty()) return fail(QStringLiteral("empty sessionId in HandoffSession"));
        st.pid = pid_t(sObj.value(QStringLiteral("pid")).toInteger(-1));
        st.exited = sObj.value(QStringLiteral("exited")).toBool(false);
        st.exitCode = sObj.value(QStringLiteral("exitCode")).toInt(-1);
        st.exitedAtMs = qint64(sObj.value(QStringLiteral("exitedAtMs")).toInteger(0));
        st.createdAtMs = qint64(sObj.value(QStringLiteral("createdAtMs")).toInteger(0));
        st.spawnCwd = sObj.value(QStringLiteral("spawnCwd")).toString();
        if (sObj.value(QStringLiteral("meta")).isObject()) st.meta = sObj.value(QStringLiteral("meta")).toObject();
        if (sObj.value(QStringLiteral("agentState")).isObject())
            st.agentState = sObj.value(QStringLiteral("agentState")).toObject();
        // An older daemon doesn't say; meta.headless is nearly the same.
        st.paneless = sObj.value(QStringLiteral("paneless")).toBool(st.meta.value(QStringLiteral("headless")).toBool());
        st.lastCols = std::max(1, sObj.value(QStringLiteral("lastCols")).toInt(80));
        st.lastRows = std::max(1, sObj.value(QStringLiteral("lastRows")).toInt(24));
        st.lastPixelWidth = std::max(0, sObj.value(QStringLiteral("lastPixelWidth")).toInt(0));
        st.lastPixelHeight = std::max(0, sObj.value(QStringLiteral("lastPixelHeight")).toInt(0));
        st.replayCapacity = qsizetype(std::max<qint64>(0, sObj.value(QStringLiteral("replayCapacity")).toInteger(m_defaultReplayCapacity)));
        st.totalOutputBytes = quint64(std::max<qint64>(0, sObj.value(QStringLiteral("totalOutputBytes")).toInteger(0)));
        st.initialPid = pid_t(sObj.value(QStringLiteral("initialPid")).toInteger(st.pid > 0 ? st.pid : 0));
        st.sizeOwnerWindowToken = sObj.value(QStringLiteral("sizeOwnerWindowToken")).toString().trimmed();
        const qsizetype replayBytes = qsizetype(std::max<qint64>(0, sObj.value(QStringLiteral("replayBytes")).toInteger(0)));
        const int fdCount = sObj.value(QStringLiteral("fdCount")).toInt(0);
        const bool hasMaster = sObj.value(QStringLiteral("hasMasterFd")).toBool(false);
        const bool hasPidFd = sObj.value(QStringLiteral("hasPidFd")).toBool(false);

        if (fdCount > 0) {
            int fds[4] = {-1, -1, -1, -1};
            if (!recvFds(fd, fds, fdCount, 5000))
                return fail(QStringLiteral("failed to receive %1 fds for session %2").arg(fdCount).arg(st.id));
            int idx = 0;
            if (hasMaster && idx < fdCount) st.masterFd = fds[idx++];
            if (hasPidFd && idx < fdCount) st.pidfd = fds[idx++];
            while (idx < fdCount) {
                if (fds[idx] >= 0) ::close(fds[idx]);
                ++idx;
            }
        }

        st.replayData.reserve(replayBytes);
        while (st.replayData.size() < replayBytes) {
            Frame rFrame;
            if (!readFrameExactFd(fd, rFrame, 5000) || rFrame.type != FrameType::HandoffReplay) {
                if (st.masterFd >= 0) ::close(st.masterFd);
                if (st.pidfd >= 0) ::close(st.pidfd);
                return fail(QStringLiteral("failed to read HandoffReplay for session %1").arg(st.id));
            }
            st.replayData.append(rFrame.payload);
        }
        staged.append(std::move(st));
    }

    Frame endFrame;
    if (!readFrameExactFd(fd, endFrame, 5000)) return fail(QStringLiteral("did not receive HandoffEnd"));
    if (endFrame.type == FrameType::HandoffState) {
        stagedHandoffState = QJsonDocument::fromJson(endFrame.payload).object();
        if (!readFrameExactFd(fd, endFrame, 5000)) return fail(QStringLiteral("did not receive HandoffEnd"));
    }
    if (endFrame.type != FrameType::HandoffEnd) return fail(QStringLiteral("did not receive HandoffEnd"));

    ::unlink(tempEncoded.constData());
    {
        QString bindErr;
        tempListenFd = bindListeningSocket(tempSocketPath, bindErr);
        if (tempListenFd < 0) return fail(QStringLiteral("cannot bind takeover socket: %1").arg(bindErr));
    }

    // 4. Commit: old daemon will unlink m_socketPath, release all PTYs, and reply HandoffAck.
    const QByteArray commit = encodeFrame(FrameType::HandoffCommit);
    if (!writeAllFd(fd, commit.constData(), commit.size(), 5000))
        return fail(QStringLiteral("failed to send HandoffCommit"));

    Frame commitAck;
    if (!readFrameExactFd(fd, commitAck, 5000) || commitAck.type != FrameType::HandoffAck)
        return fail(QStringLiteral("did not receive HandoffAck"));
    const QJsonObject commitObj = QJsonDocument::fromJson(commitAck.payload).object();
    if (!commitObj.value(QStringLiteral("ok")).toBool(false))
        return fail(commitObj.value(QStringLiteral("error")).toString(QStringLiteral("HandoffCommit rejected")));
    ::close(fd);

    if (m_afterCommitHook) m_afterCommitHook();

    // 5. Move the listener we already bound onto the socket path. rename() is
    //    atomic and replaces whatever is there, so no other process can slip
    //    in between the old daemon's unlink and our bind. From here on the
    //    sessions are ours: whatever happens, they are adopted, never closed.
    bool bound = false;
    {
        const SocketPathLock lock(m_socketPath);
        if (::rename(tempEncoded.constData(), encoded.constData()) == 0) {
            const int listenFd = tempListenFd;
            tempListenFd = -1;
            bound = finishListen(listenFd);
        } else {
            logMessage(QStringLiteral("cortlandd"),
                       QStringLiteral("takeover rename onto %1 failed: %2")
                           .arg(m_socketPath, QString::fromLocal8Bit(std::strerror(errno))));
        }
    }
    if (!bound) {
        dropTempListener();
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (listen()) {
                bound = true;
                break;
            }
            ::usleep(10000);
        }
    }
    if (!bound) {
        logMessage(QStringLiteral("cortlandd"),
                   QStringLiteral("takeover listen failed: %1; keeping adopted sessions and retrying").arg(m_lastError));
        retryListenLater();
    }

    // 6. Activate all adopted sessions.
    for (StagedSession& st : staged) {
        auto* session = new DaemonSession(st.replayCapacity);
        session->id = st.id;
        session->spawnCwd = st.spawnCwd;
        session->meta = st.meta;
        session->paneless = st.paneless;
        session->applyAgentStateJson(st.agentState);
        session->createdAtMs = st.createdAtMs;
        session->lastCols = st.lastCols;
        session->lastRows = st.lastRows;
        session->lastPixelWidth = st.lastPixelWidth;
        session->lastPixelHeight = st.lastPixelHeight;
        session->exited = st.exited;
        session->exitCode = st.exitCode;
        session->exitedAtMs = st.exitedAtMs;
        session->initialPid = st.initialPid > 0 ? st.initialPid : st.pid;
        session->handoffSizeOwnerToken = st.sizeOwnerWindowToken;
        if (!st.replayData.isEmpty()) {
            session->replay.append(st.replayData);
            session->pasteMode.feed(st.replayData);
        }
        session->totalOutputBytes = std::max<quint64>(st.totalOutputBytes, quint64(st.replayData.size()));

        if (!st.exited && st.masterFd >= 0 && st.pid > 0) {
            session->pty = new Pty(this);
            const QString sid = st.id;
            connect(session->pty, &PtyBackend::output, this, [this, sid](const QByteArray& data) {
                onSessionOutput(sid, data);
            });
            connect(session->pty, &PtyBackend::finished, this, [this, sid](int exitCode) {
                onSessionExited(sid, exitCode);
            });
            if (!session->pty->adopt(st.masterFd, st.pidfd, st.pid)) {
                ::close(st.masterFd);
                if (st.pidfd >= 0) ::close(st.pidfd);
                delete session->pty;
                session->pty = nullptr;
                session->exited = true;
                session->exitCode = -1;
                session->exitedAtMs = QDateTime::currentMSecsSinceEpoch();
            }
            st.masterFd = -1;
            st.pidfd = -1;
            // On the same socket, in the folder its sandbox has mounted. Without
            // it the pane has no network: never more.
            if (QString why; !session->exited && !session->openProxy(&why))
                logMessage(QStringLiteral("cortlandd"),
                           QStringLiteral("pane %1 is offline: %2").arg(session->paneId(), why));
        } else {
            if (st.masterFd >= 0) {
                ::close(st.masterFd);
                st.masterFd = -1;
            }
            if (st.pidfd >= 0) {
                ::close(st.pidfd);
                st.pidfd = -1;
            }
        }
        m_sessions.insert(session->id, session);
        connectSessionAgent(session);
        // The cortlandd before may have been one that didn't record it.
        if (session->isSandboxed()) gitguard::recordSandbox(session->sandboxRoot());
    }

    applyHandoffState(stagedHandoffState);
    reloadOpenTasksFromSessions();
    restoreRisk(stagedHandoffState.value(QStringLiteral("risk")).toObject());
    restoreChecks(stagedHandoffState.value(QStringLiteral("checks")).toObject());
    pruneExitedSessions();
    scheduleExitedPrune();
    updateIdleTimer();
    logMessage(QStringLiteral("cortlandd"),
               QStringLiteral("takeover complete: adopted %1 sessions on %2").arg(m_sessions.size()).arg(m_socketPath));
    return true;
}

void DaemonServer::close() {
    m_shuttingDown = true;
    flushDirtyTasks();
    m_idleTimer.stop();
    m_exitedPruneTimer.stop();
    m_proofDirTimer.stop();
    if (m_proofAgain) m_proofAgain->stopAll(QStringLiteral("Cortland stopped before it finished"));
    if (m_verify) m_verify->stopAll(QStringLiteral("cortlandd shutting down"));
    failAllWaiters(QStringLiteral("cortlandd shutting down"));
    stopControlSockets();
    if (m_approvalDesk) m_approvalDesk->drainAll();
    failPendingForwards(QStringLiteral("cortlandd shutting down"), true);
    m_windows.clear();
    m_lastActiveWindowToken.clear();
    if (m_acceptNotifier) {
        m_acceptNotifier->setEnabled(false);
        delete m_acceptNotifier;
        m_acceptNotifier = nullptr;
    }
    // The clients are deleted here without onClientDisconnected, so drop every
    // session's attachment pointers first: destroySession below reads s->attachments.
    for (DaemonSession* s : std::as_const(m_sessions)) s->attachments.clear();
    const QList<DaemonClient*> clients = m_clients.values();
    m_clients.clear();
    for (DaemonClient* c : clients) {
        c->disconnect(this);
        c->closeNow();
        delete c;
    }
    const QList<QString> ids = m_sessions.keys();
    for (const QString& id : ids) destroySession(id, true);
    flushDirtyTasks();  // checks that were stopped
    if (m_listenFd >= 0) {
        ::close(m_listenFd);
        m_listenFd = -1;
        ::unlink(QFile::encodeName(m_socketPath).constData());
    }
}

void DaemonServer::onAccept() {
    while (m_listenFd >= 0) {
        const int cfd = ::accept4(m_listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        struct ucred cred{};
        socklen_t credLen = sizeof(cred);
        if (::getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &credLen) != 0 || credLen != sizeof(cred) ||
            cred.uid != ::getuid()) {
            ::close(cfd);
            continue;
        }
        auto* client = new DaemonClient(cfd, this);
        m_clients.insert(client);
        connect(client, &DaemonClient::frameReceived, this, &DaemonServer::onFrame);
        connect(client, &DaemonClient::disconnected, this, &DaemonServer::onClientDisconnected);
        updateIdleTimer();
    }
}

void DaemonServer::onClientDisconnected(DaemonClient* client) {
    if (!m_clients.remove(client)) return;
    cleanupClientFs(client);

    bool windowRemoved = false;
    QString removedWindowToken;
    for (int i = m_windows.size() - 1; i >= 0; --i) {
        if (m_windows[i].client == client) {
            removedWindowToken = m_windows[i].windowToken;
            m_windows.removeAt(i);
            windowRemoved = true;
            break;
        }
    }
    if (windowRemoved) {
        const bool noWindowsLeft = m_windows.isEmpty();
        failPendingForwardsForWindow(removedWindowToken,
                                     noWindowsLeft ? QStringLiteral("No window attached")
                                                   : QStringLiteral("Window disconnected"),
                                     noWindowsLeft);
        if (m_lastActiveWindowToken == removedWindowToken) {
            m_lastActiveWindowToken.clear();
            qint64 bestMs = -1;
            for (const WindowAttachment& w : std::as_const(m_windows)) {
                if (!w.client || w.client->isClosed()) continue;
                if (w.lastActiveMs > bestMs) {
                    bestMs = w.lastActiveMs;
                    m_lastActiveWindowToken = w.windowToken;
                }
            }
            if (const WindowAttachment* active = findWindowByTokenConst(m_lastActiveWindowToken)) {
                m_focusedPaneId = active->focusedPaneId;
            }
        }
        if (!m_windows.isEmpty()) pushWindowList();
    }

    detachPtyClient(client);
    if (windowRemoved) takeUpTurns();  // it may have checked panes that are ours now
    client->deleteLater();
    updateIdleTimer();
}

void DaemonServer::onFrame(DaemonClient* client, Frame frame) {
    if (frame.type == FrameType::Hello) {
        handleHello(client, frame.payload);
        return;
    }
    if (!client->handshaked()) {
        client->sendFrame(FrameType::Error, QByteArrayLiteral("handshake required"));
        client->closeWhenFlushed();
        return;
    }
    switch (frame.type) {
    case FrameType::Spawn: handleSpawn(client, frame.payload); break;
    case FrameType::Attach: handleAttach(client, frame.payload); break;
    case FrameType::Input: handleInput(client, frame.payload); break;
    case FrameType::Resize: handleResize(client, frame.payload); break;
    case FrameType::Kill: handleKill(client, frame.payload); break;
    case FrameType::KillAll: handleKillAll(client); break;
    case FrameType::List: handleList(client); break;
    case FrameType::HandoffRequest: handleHandoffRequest(client, frame.payload); break;
    case FrameType::WindowAttach:
        if (m_rejectWindowAttach) {
            client->sendFrame(FrameType::Error, QByteArrayLiteral("unknown frame type"));
            break;
        }
        handleWindowAttach(client, frame.payload);
        break;
    case FrameType::WindowUpdate: handleWindowUpdate(client, frame.payload); break;
    case FrameType::ForwardResponse: handleForwardResponse(client, frame.payload); break;
    case FrameType::FsRequest:
        if (m_disableFsCapabilities) {
            client->sendFrame(FrameType::Error, QByteArrayLiteral("unknown frame type"));
            break;
        }
        handleFsRequest(client, frame.payload);
        break;
    case FrameType::FsCancel:
        if (m_disableFsCapabilities) {
            client->sendFrame(FrameType::Error, QByteArrayLiteral("unknown frame type"));
            break;
        }
        handleFsCancel(client, frame.payload);
        break;
    case FrameType::FsWatch:
        if (m_disableFsCapabilities) {
            client->sendFrame(FrameType::Error, QByteArrayLiteral("unknown frame type"));
            break;
        }
        handleFsWatch(client, frame.payload);
        break;
    default:
        client->sendFrame(FrameType::Error, QByteArrayLiteral("unknown frame type"));
        break;
    }
}

void DaemonServer::handleHello(DaemonClient* client, const QByteArray& payload) {
    uint32_t clientVersion = 0;
    if (!decodeHello(payload, clientVersion)) {
        client->sendRaw(encodeHelloAck(m_protocolVersion, false, QStringLiteral("malformed Hello frame")));
        client->closeWhenFlushed();
        return;
    }
    if (clientVersion < kMinProtocolVersion || clientVersion > m_protocolVersion) {
        const QString msg = QStringLiteral("protocol version mismatch: client v%1, cortlandd v%2")
                                .arg(clientVersion)
                                .arg(m_protocolVersion);
        client->sendRaw(encodeHelloAck(m_protocolVersion, false, msg));
        client->closeWhenFlushed();
        return;
    }
    client->setHandshaked(true);
    client->sendRaw(encodeHelloAck(m_protocolVersion, true, {}, m_buildId));
}

void DaemonServer::handleSpawn(DaemonClient* client, const QByteArray& payload) {
    const QJsonDocument doc = QJsonDocument::fromJson(payload);
    if (!doc.isObject()) {
        client->sendJson(FrameType::Spawned, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("invalid spawn JSON")}});
        return;
    }
    const QJsonObject obj = doc.object();
    const QString winToken = obj.value(QStringLiteral("windowToken")).toString().trimmed();
    if (!winToken.isEmpty() && hasAttachedWindow() && !findWindowByToken(winToken)) {
        client->sendJson(FrameType::Spawned, {
            {QStringLiteral("ok"), false},
            {QStringLiteral("displaced"), true},
            {QStringLiteral("error"), QStringLiteral("Window displaced by takeover")},
        });
        return;
    }
    QString sessionId = obj.value(QStringLiteral("sessionId")).toString().trimmed();
    if (sessionId.isEmpty() || m_sessions.contains(sessionId)) sessionId = generateSessionId();

    QString program = obj.value(QStringLiteral("program")).toString();
    QStringList args;
    for (const QJsonValue& v : obj.value(QStringLiteral("args")).toArray()) args << v.toString();
    QString cwd = obj.value(QStringLiteral("cwd")).toString();
    QStringList env;
    for (const QJsonValue& v : obj.value(QStringLiteral("env")).toArray()) env << v.toString();
    const int cols = std::max(1, obj.value(QStringLiteral("cols")).toInt(80));
    const int rows = std::max(1, obj.value(QStringLiteral("rows")).toInt(24));
    const int pixelWidth = std::max(0, obj.value(QStringLiteral("pixelWidth")).toInt(0));
    const int pixelHeight = std::max(0, obj.value(QStringLiteral("pixelHeight")).toInt(0));
    bool scopedToSelf = obj.value(QStringLiteral("scopedToSelf")).toBool(false);
    bool replaceEnv = obj.value(QStringLiteral("replaceEnv")).toBool(false);
    const qsizetype replayCap = obj.contains(QStringLiteral("replayCapacity"))
                                    ? qsizetype(std::max<qint64>(0, obj.value(QStringLiteral("replayCapacity")).toInteger(m_defaultReplayCapacity)))
                                    : m_defaultReplayCapacity;
    QJsonObject meta = obj.value(QStringLiteral("meta")).isObject() ? obj.value(QStringLiteral("meta")).toObject() : QJsonObject{};

    // Step 3 (Remote Attach): when serverPrepare is true, prepare the shell/argv,
    // environment, control socket path, and bwrap sandbox on the remote host
    // instead of trusting local laptop paths or environment.
    if (obj.value(QStringLiteral("serverPrepare")).toBool(false)) {
        // The pane's --rcfile/ZDOTDIR and shims must exist: an update's cleanup
        // or a manual delete may have removed them since startup. Unchanged
        // files are left alone, so this is a few small reads.
        shellintegration::install();
        panelaunch::Request req;
        QString paneId = meta.value(QStringLiteral("paneId")).toString().trimmed();
        if (paneId.isEmpty()) paneId = obj.value(QStringLiteral("paneId")).toString().trimmed();
        if (paneId.isEmpty()) {
            QStringList taken;
            taken.reserve(m_sessions.size());
            for (const DaemonSession* s : m_sessions) taken << s->paneId();
            paneId = panenames::newPaneId(taken);
        }
        meta[QStringLiteral("paneId")] = paneId;
        req.paneId = paneId;
        if (obj.value(QStringLiteral("argv")).isArray()) {
            for (const QJsonValue& v : obj.value(QStringLiteral("argv")).toArray()) req.argv << v.toString();
        } else if (!program.isEmpty()) {
            req.argv << program;
            req.argv += args;
        }
        req.startDirectory = cwd.isEmpty() ? QDir::homePath() : cwd;
        // Remote serverPrepare always bases the pane environment on this remote
        // daemon's own process environment (never a local laptop window's env).
        req.baseEnv = {};
        req.extraEnv = env;
        req.controlSocketPath = m_controlSocketPath;
        req.sandboxSocketPath = m_sandboxControlSocketPath;
        req.daemonSocketPath = m_socketPath;
        const bool defaultSandbox = m_config ? m_config->sandboxEnabled() : false;
        req.sandboxed = obj.contains(QStringLiteral("sandbox"))
                            ? obj.value(QStringLiteral("sandbox")).toBool(defaultSandbox)
                            : meta.value(QStringLiteral("sandbox")).toBool(defaultSandbox);
        const bool defaultNet = m_config ? m_config->sandboxAllowNetwork() : true;
        req.sandboxAllowNetwork = obj.contains(QStringLiteral("sandboxAllowNetwork"))
                                      ? obj.value(QStringLiteral("sandboxAllowNetwork")).toBool(defaultNet)
                                      : meta.value(QStringLiteral("sandboxAllowNetwork")).toBool(defaultNet);
        if (obj.value(QStringLiteral("sandboxConfine")).isObject())
            req.sandboxConfine = obj.value(QStringLiteral("sandboxConfine")).toObject().toVariantMap();

        const panelaunch::Spec spec = panelaunch::buildSpec(panelaunch::configFields(m_config), req);
        const panelaunch::Result launch = panelaunch::prepare(spec);
        if (!launch.ok) {
            client->sendJson(FrameType::Spawned, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), launch.error}});
            return;
        }
        program = launch.program;
        args = launch.args;
        cwd = launch.workingDirectory;
        env = launch.mergedEnv;
        scopedToSelf = launch.scopedToSelf;
        replaceEnv = true;
        meta[QStringLiteral("cwd")] = cwd;
        meta[QStringLiteral("proofDir")] = launch.proofDir;  // this host's, whatever the client sent
        if (!req.argv.isEmpty()) meta[QStringLiteral("argv")] = QJsonArray::fromStringList(req.argv);
        const bool isSandboxed = req.sandboxed.value_or(false);
        meta[QStringLiteral("sandbox")] = isSandboxed;
        meta.remove(QStringLiteral("sandboxHosts"));
        meta.remove(QStringLiteral("sandboxProxySocket"));
        if (isSandboxed) {
            meta[QStringLiteral("sandboxRoot")] = launch.sandboxRoot;
            meta[QStringLiteral("sandboxGitCommonDir")] = launch.sandboxGitCommonDir;
            meta[QStringLiteral("sandboxAllowNetwork")] = launch.sandboxAllowNetwork;
            meta[QStringLiteral("sandboxGitConfigProtected")] = launch.sandboxGitConfigProtected;
            if (launch.sandboxHosts) {
                meta[QStringLiteral("sandboxHosts")] = QJsonArray::fromStringList(*launch.sandboxHosts);
                meta[QStringLiteral("sandboxProxySocket")] = launch.sandboxProxySocket;
            }
        }
    }

    auto* session = new DaemonSession(replayCap);
    session->id = sessionId;
    session->spawnCwd = cwd;
    session->meta = meta;
    session->createdAtMs = QDateTime::currentMSecsSinceEpoch();
    session->lastCols = cols;
    session->lastRows = rows;
    session->lastPixelWidth = pixelWidth;
    session->lastPixelHeight = pixelHeight;
    session->pty = new Pty(this);
    session->pty->setScopedToSelf(scopedToSelf);
    session->pty->setReplaceEnvironment(replaceEnv);

    connect(session->pty, &PtyBackend::output, this, [this, sessionId](const QByteArray& data) {
        onSessionOutput(sessionId, data);
    });
    connect(session->pty, &PtyBackend::finished, this, [this, sessionId](int exitCode) {
        onSessionExited(sessionId, exitCode);
    });

    if (QString why; !session->openProxy(&why)) {
        delete session;
        client->sendJson(FrameType::Spawned, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}});
        return;
    }
    if (!session->pty->start(program, args, cwd, env, cols, rows, pixelWidth, pixelHeight)) {
        session->closeProxy();
        delete session;
        client->sendJson(FrameType::Spawned, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("failed to start PTY")}});
        return;
    }

    // Detach any previously attached session on this client connection.
    detachPtyClient(client);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    session->attachments.append(PtyAttachment{client, winToken, cols, rows, pixelWidth, pixelHeight, nowMs});
    session->sizeOwnerWindowToken = winToken;
    client->setAttachedSessionId(sessionId);
    if (!winToken.isEmpty()) {
        client->setWindowToken(winToken);
        if (WindowAttachment* w = findWindowByToken(winToken)) {
            w->lastActiveMs = nowMs;
            m_lastActiveWindowToken = winToken;
        }
    }
    m_sessions.insert(sessionId, session);
    session->initialPid = session->pty->pid();
    connectSessionAgent(session);
    reloadOpenTasksFromSessions();
    queueLookForQueues();
    updateIdleTimer();

    QJsonObject spawnedReply{
        {QStringLiteral("ok"), true},
        {QStringLiteral("sessionId"), sessionId},
        {QStringLiteral("pid"), qint64(session->pty->pid())},
    };
    if (!cwd.isEmpty()) spawnedReply[QStringLiteral("cwd")] = cwd;
    if (!session->paneId().isEmpty()) spawnedReply[QStringLiteral("paneId")] = session->paneId();
    if (session->isSandboxed()) spawnedReply[QStringLiteral("sandbox")] = true;
    client->sendJson(FrameType::Spawned, spawnedReply);
    // A pane of the queue's that opened after its start failed, as when its
    // window went (after this reply: refused, the window would run it itself).
    if (queueSpawnHasFailed(*session))
        QTimer::singleShot(0, this, [this, pane = session->paneId()] { queueClosePane(pane); });
    else if (queueStrayReviewer(*session)) QTimer::singleShot(0, this, [this] { queueCloseStrayReviewers(); });

    // Tell the other attached windows (Step 4b); the spawning window already
    // has the pane, and a lone window gets nothing new.
    if (m_windows.size() > 1) {
        DaemonClient* spawner = winToken.isEmpty() ? nullptr : [&]() -> DaemonClient* {
            const WindowAttachment* w = findWindowByTokenConst(winToken);
            return w ? w->client : nullptr;
        }();
        pushStateEventExcept({
            {QStringLiteral("kind"), QStringLiteral("session_opened")},
            {QStringLiteral("sessionId"), sessionId},
            {QStringLiteral("paneId"), session->paneId()},
            {QStringLiteral("meta"), session->meta},
        }, spawner);
    }
}

void DaemonServer::handleAttach(DaemonClient* client, const QByteArray& payload) {
    const QJsonDocument doc = QJsonDocument::fromJson(payload);
    if (!doc.isObject()) {
        client->sendJson(FrameType::Attached, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("invalid attach JSON")}});
        return;
    }
    const QJsonObject obj = doc.object();
    const QString winToken = obj.value(QStringLiteral("windowToken")).toString().trimmed();
    if (!winToken.isEmpty() && hasAttachedWindow() && !findWindowByToken(winToken)) {
        client->sendJson(FrameType::Attached, {
            {QStringLiteral("ok"), false},
            {QStringLiteral("displaced"), true},
            {QStringLiteral("error"), QStringLiteral("Window displaced by takeover")},
        });
        return;
    }
    const QString sessionId = obj.value(QStringLiteral("sessionId")).toString().trimmed();
    DaemonSession* session = m_sessions.value(sessionId, nullptr);
    if (!session) {
        client->sendJson(FrameType::Attached, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("session not found")}});
        return;
    }

    const int cols = obj.value(QStringLiteral("cols")).toInt(session->lastCols);
    const int rows = obj.value(QStringLiteral("rows")).toInt(session->lastRows);
    const int pixelWidth = obj.value(QStringLiteral("pixelWidth")).toInt(session->lastPixelWidth);
    const int pixelHeight = obj.value(QStringLiteral("pixelHeight")).toInt(session->lastPixelHeight);

    const QString prev = client->attachedSessionId();
    if (!prev.isEmpty() && prev != sessionId) {
        detachPtyClient(client);
    }
    // Within one window an Attach replaces that window's previous connection
    // to this session (4a behavior): after laptop sleep or an SSH drop the
    // old connection can linger half-open. Detach it directly, without owner
    // fallback, so this connection keeps the window's size ownership below;
    // it gets no more output and its input is ignored. It is not closed: a
    // still-live old DaemonPty would reconnect and re-attach, and the two
    // connections would keep displacing each other. Different windows
    // (tokens) still attach side by side.
    if (!winToken.isEmpty()) {
        for (int i = session->attachments.size() - 1; i >= 0; --i) {
            DaemonClient* other = session->attachments[i].client;
            if (other == client || session->attachments[i].windowToken != winToken) continue;
            session->attachments.removeAt(i);
            if (other && other->attachedSessionId() == sessionId) other->setAttachedSessionId({});
        }
    }
    const bool ours = ownsChecks(session);
    leaveTurn(session);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (PtyAttachment* existing = session->findAttachment(client)) {
        existing->windowToken = winToken;
        if (cols > 0) existing->cols = cols;
        if (rows > 0) existing->rows = rows;
        existing->pixelWidth = std::max(0, pixelWidth);
        existing->pixelHeight = std::max(0, pixelHeight);
        existing->lastActiveMs = nowMs;
    } else {
        session->attachments.append(PtyAttachment{client, winToken, std::max(1, cols), std::max(1, rows),
                                                  std::max(0, pixelWidth), std::max(0, pixelHeight), nowMs});
    }
    client->setAttachedSessionId(sessionId);
    if (!winToken.isEmpty()) client->setWindowToken(winToken);
    // A session started with no pane has one now: it reopens like any other.
    // Not when the window only shows it for a while (the Agents inbox's
    // agent view, keepHeadless): it stays headless, listed in the inbox and
    // not reopened in a tab, once that view detaches.
    const bool wasPaneless = session->paneless;
    if (!obj.value(QStringLiteral("keepHeadless")).toBool(false)) {
        session->meta.remove(QStringLiteral("headless"));
        session->paneless = false;
    }
    if (ownsChecks(session)) {
        // A queue worker's stay here, in a tab too: a run goes on.
        if (!session->turnsHere) takeUpTurns();
    } else if (session->paneless) {
        dropChecks(session, false);  // an older window checks what it shows
    } else if (wasPaneless || ours) {
        // A turn under way ends in the window, which scans it.
        if (const WindowAttachment* w = findWindowByTokenConst(winToken); w && w->client && m_turns) {
            if (const QJsonObject baseline = m_turns->saveBaseline(session->paneId()); !baseline.isEmpty()) {
                w->client->sendJson(FrameType::StateEvent, {
                    {QStringLiteral("kind"), QStringLiteral("turn_released")},
                    {QStringLiteral("sessionId"), session->id},
                    {QStringLiteral("paneId"), session->paneId()},
                    {QStringLiteral("baseline"), baseline},
                });
            }
        }
        if (m_turns) {
            QJsonObject turn = m_turns->savePane(session->paneId());
            turn.remove(QStringLiteral("finishedFrom"));
            if (!turn.isEmpty()) m_windowTurns.insert(session->paneId(), turn);
        }
        // Its checks are the window's from here on.
        if (const WindowAttachment* w = findWindowByTokenConst(winToken); w && w->client && m_verify) {
            const QVariantMap saved = m_verify->savePane(session->paneId());
            if (!saved.isEmpty() && !session->exited) {
                w->client->sendJson(FrameType::StateEvent, {
                    {QStringLiteral("kind"), QStringLiteral("checks_released")},
                    {QStringLiteral("sessionId"), session->id},
                    {QStringLiteral("paneId"), session->paneId()},
                    {QStringLiteral("checks"), QJsonObject::fromVariantMap(saved)},
                });
            }
        }
        dropChecks(session, false);
    }

    const bool sendReplay = obj.value(QStringLiteral("replay")).toBool(true);
    QByteArray replay;
    if (sendReplay) {
        replay = session->replay.snapshot();
        // Output was dropped from the front of the ring: start cleanly.
        replay = cleanReplayStart(replay, session->totalOutputBytes > quint64(replay.size()));
    }
    if (session->exited) {
        // Detached session already exited: deliver its replay and final exit
        // code, then discard it when no attachments remain (unless the risky
        // change alarm still needs it).
        client->sendJson(FrameType::Attached, {
            {QStringLiteral("ok"), true},
            {QStringLiteral("sessionId"), session->id},
            {QStringLiteral("pid"), qint64(0)},
            {QStringLiteral("exited"), true},
            {QStringLiteral("exitCode"), session->exitCode},
            {QStringLiteral("replayBytes"), qint64(replay.size())},
            {QStringLiteral("agentState"), session->agentStateJson()},
        });
        for (qsizetype off = 0; off < replay.size(); off += kReplayChunkSize) {
            const qsizetype chunkLen = std::min(kReplayChunkSize, replay.size() - off);
            client->sendRaw(encodeFrame(FrameType::Output, replay.constData() + off, chunkLen));
        }
        client->sendFrame(FrameType::ReplayDone);
        client->sendRaw(encodeExited(session->exitCode));
        session->removeAttachment(client);
        client->setAttachedSessionId({});
        if (session->attachments.isEmpty() && !keptForRisk(session)) destroySession(session->id, false);
        return;
    }

    QJsonObject agentState = session->agentStateJson();
    addRefusedHosts(session, agentState);
    if (const QJsonObject turn = turnUnderWay(session); !turn.isEmpty()) agentState[QStringLiteral("turn")] = turn;
    client->sendJson(FrameType::Attached, {
        {QStringLiteral("ok"), true},
        {QStringLiteral("sessionId"), session->id},
        {QStringLiteral("pid"), qint64(session->pty->pid())},
        {QStringLiteral("exited"), false},
        {QStringLiteral("exitCode"), 0},
        {QStringLiteral("replayBytes"), qint64(replay.size())},
        {QStringLiteral("agentState"), agentState},
    });

    // Stream retained raw PTY output in bounded chunks, then ReplayDone.
    for (qsizetype off = 0; off < replay.size(); off += kReplayChunkSize) {
        const qsizetype chunkLen = std::min(kReplayChunkSize, replay.size() - off);
        client->sendRaw(encodeFrame(FrameType::Output, replay.constData() + off, chunkLen));
    }
    client->sendFrame(FrameType::ReplayDone);

    // Size ownership on attach:
    // - If recovering from a --takeover handoff and this is the saved sizeOwner,
    //   reclaim ownership immediately.
    // - If recovering from a handoff and another window was sizeOwner, defer
    //   ownership with a short grace timer so the old owner can reconnect first.
    // - Otherwise, if this is the first/only attached client (or no owner is
    //   currently attached), become sizeOwner and apply size + SIGWINCH.
    if (!session->handoffSizeOwnerToken.isEmpty()) {
        if (!winToken.isEmpty() && winToken == session->handoffSizeOwnerToken) {
            session->handoffSizeOwnerToken.clear();
            promoteSizeOwner(session, winToken, client, /*forceApply=*/true);
        } else {
            scheduleHandoffSizeOwnerFallback(session->id);
        }
    } else if (session->attachments.size() == 1 ||
               (!session->sizeOwnerWindowToken.isEmpty() && !session->findAttachmentByWindow(session->sizeOwnerWindowToken))) {
        promoteSizeOwner(session, winToken, client, /*forceApply=*/true);
    } else if (!winToken.isEmpty() && winToken == session->sizeOwnerWindowToken) {
        promoteSizeOwner(session, winToken, client, /*forceApply=*/true);
    } else {
        // Another window owns the size: tell the joining window what it is,
        // so it renders at the owner's size instead of its own (Step 4c).
        pushSessionSize(session);
    }
}

void DaemonServer::handleInput(DaemonClient* client, const QByteArray& payload) {
    const QString sid = client->attachedSessionId();
    if (sid.isEmpty() || payload.isEmpty()) return;
    if (DaemonSession* s = m_sessions.value(sid, nullptr); s && s->pty) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        // What the window's terminal sends by itself (focus and mouse
        // reports, replies to the program's queries) isn't someone typing.
        if (feedInputBox(s, payload)) s->lastUserInputMs = nowMs;
        if (s->agent) s->agent->handleInput(payload);
        s->pty->write(payload);
        if (PtyAttachment* att = s->findAttachment(client)) {
            att->lastActiveMs = nowMs;
        }
        const QString tok = client->windowToken();
        if (!tok.isEmpty()) {
            if (WindowAttachment* w = findWindowByToken(tok)) {
                w->lastActiveMs = nowMs;
                m_lastActiveWindowToken = tok;
            }
        }
        promoteSizeOwner(s, tok, client, /*forceApply=*/false);
    }
}

void DaemonServer::handleResize(DaemonClient* client, const QByteArray& payload) {
    const QString sid = client->attachedSessionId();
    if (sid.isEmpty()) return;
    int cols = 0, rows = 0, pxW = 0, pxH = 0;
    if (!decodeResize(payload, cols, rows, pxW, pxH)) return;
    if (DaemonSession* s = m_sessions.value(sid, nullptr); s && s->pty && cols > 0 && rows > 0) {
        if (PtyAttachment* att = s->findAttachment(client)) {
            att->cols = cols;
            att->rows = rows;
            att->pixelWidth = pxW;
            att->pixelHeight = pxH;
        }
        const QString tok = client->windowToken();
        // Only the size owner's resize reaches the PTY; another window's is
        // stored for when it becomes the owner. Token-less (pre-4b) clients
        // all count as one window. While a --takeover handoff waits for the
        // old owner to reconnect, nobody resizes.
        const bool isOwner = s->handoffSizeOwnerToken.isEmpty() && tok == s->sizeOwnerWindowToken;
        if (!isOwner) return;
        const bool changed = cols != s->lastCols || rows != s->lastRows;
        s->lastCols = cols;
        s->lastRows = rows;
        s->lastPixelWidth = pxW;
        s->lastPixelHeight = pxH;
        s->pty->resize(cols, rows, pxW, pxH);
        if (changed) pushSessionSize(s);
    }
}

void DaemonServer::handleKill(DaemonClient* client, const QByteArray& payload) {
    const QString sid = payload.isEmpty() ? client->attachedSessionId() : QString::fromUtf8(payload).trimmed();
    const bool existed = !sid.isEmpty() && m_sessions.contains(sid);
    if (existed) destroySession(sid, true);
    client->sendJson(FrameType::Ack, {{QStringLiteral("ok"), true}, {QStringLiteral("killed"), existed ? 1 : 0}});
}

void DaemonServer::handleKillAll(DaemonClient* client) {
    const QList<QString> ids = m_sessions.keys();
    for (const QString& id : ids) destroySession(id, true);
    client->sendJson(FrameType::Ack, {{QStringLiteral("ok"), true}, {QStringLiteral("killed"), int(ids.size())}});
}

void DaemonServer::handleList(DaemonClient* client) {
    QList<const DaemonSession*> ordered;
    ordered.reserve(m_sessions.size());
    for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) ordered << it.value();
    std::stable_sort(ordered.begin(), ordered.end(), [](const DaemonSession* a, const DaemonSession* b) {
        if (a->createdAtMs != b->createdAtMs) return a->createdAtMs < b->createdAtMs;
        return a->id < b->id;
    });

    QJsonArray arr;
    for (const DaemonSession* s : ordered) {
        const pid_t pid = s->pty ? s->pty->pid() : 0;
        const pid_t fgPgrp = s->pty ? s->pty->foregroundPgrp() : -1;
        const bool isCmd = !s->meta.value(QStringLiteral("command")).toString().isEmpty() ||
                           !s->meta.value(QStringLiteral("argv")).toArray().isEmpty();
        const bool busy = !s->exited && ptyutil::isProcessBusy(pid, fgPgrp, isCmd);

        QString cwd;
        if (!s->exited && s->pty) cwd = s->pty->foregroundWorkingDirectory();
        if (cwd.isEmpty()) cwd = s->meta.value(QStringLiteral("cwd")).toString();
        if (cwd.isEmpty()) cwd = s->spawnCwd;

        QJsonObject entry{
            {QStringLiteral("sessionId"), s->id},
            {QStringLiteral("pid"), qint64(pid)},
            {QStringLiteral("attached"), s->hasAttachments()},
            {QStringLiteral("attachedCount"), int(s->attachments.size())},
            {QStringLiteral("exited"), s->exited},
            {QStringLiteral("exitCode"), s->exitCode},
            {QStringLiteral("replayBytes"), qint64(s->replay.size())},
            {QStringLiteral("busy"), busy},
        };
        if (!cwd.isEmpty()) entry[QStringLiteral("cwd")] = cwd;
        if (!s->meta.isEmpty()) entry[QStringLiteral("meta")] = s->meta;
        entry[QStringLiteral("agentState")] = s->agentStateJson();
        arr.append(entry);
    }
    QJsonObject list{{QStringLiteral("sessions"), arr}};
    // Additive (protocol v2): older windows read only "sessions".
    if (!m_tabLayouts.isEmpty()) list[QStringLiteral("tabLayouts")] = tabLayoutsJson();
    client->sendJson(FrameType::SessionList, list);
}

void DaemonServer::handleHandoffRequest(DaemonClient* client, const QByteArray& payload) {
    if (m_handoffInProgress) {
        client->sendJson(FrameType::HandoffBegin,
                         {{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("handoff already in progress")}});
        client->closeWhenFlushed();
        return;
    }
    m_handoffInProgress = true;
    const QString peerBuild = QJsonDocument::fromJson(payload).object().value(QStringLiteral("buildId")).toString();
    logMessage(QStringLiteral("cortlandd"),
               QStringLiteral("starting handoff of %1 sessions to build %2").arg(m_sessions.size()).arg(peerBuild));

    client->flushSync(2000);
    client->detachForRawIO();
    const int hfd = client->fd();

    auto abortHandoff = [&](const QString& reason) {
        logMessage(QStringLiteral("cortlandd"), QStringLiteral("handoff aborted (%1); keeping %2 sessions")
                                                    .arg(reason)
                                                    .arg(m_sessions.size()));
        m_handoffInProgress = false;
        client->closeNow();
    };

    if (hfd < 0) {
        abortHandoff(QStringLiteral("client closed"));
        return;
    }

    QList<DaemonSession*> ordered;
    ordered.reserve(m_sessions.size());
    for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) ordered << it.value();
    std::stable_sort(ordered.begin(), ordered.end(), [](const DaemonSession* a, const DaemonSession* b) {
        if (a->createdAtMs != b->createdAtMs) return a->createdAtMs < b->createdAtMs;
        return a->id < b->id;
    });

    const QByteArray begin =
        encodeJsonFrame(FrameType::HandoffBegin,
                        {{QStringLiteral("ok"), true}, {QStringLiteral("sessionCount"), int(ordered.size())}});
    if (!writeAllFd(hfd, begin.constData(), begin.size(), 5000)) {
        abortHandoff(QStringLiteral("failed to send HandoffBegin"));
        return;
    }

    for (DaemonSession* s : ordered) {
        const QByteArray replay = s->replay.snapshot();
        const bool live = !s->exited && s->pty && s->pty->fd() >= 0;
        const int masterFd = live ? s->pty->fd() : -1;
        const int pidfd = live ? s->pty->pidfd() : -1;
        int fds[2];
        int fdCount = 0;
        if (masterFd >= 0) fds[fdCount++] = masterFd;
        if (pidfd >= 0) fds[fdCount++] = pidfd;

        QJsonObject sObj{
            {QStringLiteral("sessionId"), s->id},
            {QStringLiteral("pid"), qint64(live ? s->pty->pid() : 0)},
            {QStringLiteral("exited"), s->exited},
            {QStringLiteral("exitCode"), s->exitCode},
            {QStringLiteral("exitedAtMs"), s->exitedAtMs},
            {QStringLiteral("createdAtMs"), s->createdAtMs},
            {QStringLiteral("spawnCwd"), s->spawnCwd},
            {QStringLiteral("lastCols"), s->lastCols},
            {QStringLiteral("lastRows"), s->lastRows},
            {QStringLiteral("lastPixelWidth"), s->lastPixelWidth},
            {QStringLiteral("lastPixelHeight"), s->lastPixelHeight},
            {QStringLiteral("replayCapacity"), qint64(s->replay.capacity())},
            {QStringLiteral("replayBytes"), qint64(replay.size())},
            {QStringLiteral("totalOutputBytes"), qint64(s->totalOutputBytes)},
            {QStringLiteral("initialPid"), qint64(s->initialPid)},
            {QStringLiteral("fdCount"), fdCount},
            {QStringLiteral("hasMasterFd"), masterFd >= 0},
            {QStringLiteral("hasPidFd"), pidfd >= 0},
        };
        if (!s->meta.isEmpty()) sObj[QStringLiteral("meta")] = s->meta;
        if (s->paneless) sObj[QStringLiteral("paneless")] = true;
        if (!s->sizeOwnerWindowToken.isEmpty()) sObj[QStringLiteral("sizeOwnerWindowToken")] = s->sizeOwnerWindowToken;
        QJsonObject agentState = s->agentStateJson();
        // Mail typed there and not yet taken may sit in its input box: the
        // next cortlandd holds the pane's mail from the start, before any key
        // the person presses can clear it.
        if (const auto mail = m_outbox.constFind(s->paneId());
            mail != m_outbox.cend() && !mail->isEmpty() && mail->first().typed())
            agentState[QStringLiteral("inputDraft")] = true;
        // The rest is for the next cortlandd alone: windows get agentStateJson
        // without it.
        if (s->waitsAtPrompt) agentState[QStringLiteral("waitsAtPrompt")] = true;
        // All that decides whether Enter may go to that mail goes along; an
        // Enter still waiting for its turn counts as one that did nothing.
        if (s->inputBox.onlyMail()) {
            const auto mail = m_outbox.constFind(s->paneId());
            const bool clearing = mail != m_outbox.cend() && !mail->isEmpty() && mail->first().stage == OutMail::Clearing;
            agentState[QStringLiteral("inputOnlyMail")] =
                QJsonObject{{QStringLiteral("entered"), s->inputBox.enterPressed()},
                            {QStringLiteral("question"), s->leftover.question},
                            {QStringLiteral("tried"), s->leftover.tried || clearing},
                            {QStringLiteral("outputAt"), qint64(s->leftover.outputAt)}};
        }
        sObj[QStringLiteral("agentState")] = agentState;

        const QByteArray sFrame = encodeJsonFrame(FrameType::HandoffSession, sObj);
        if (!writeAllFd(hfd, sFrame.constData(), sFrame.size(), 5000)) {
            abortHandoff(QStringLiteral("failed to send HandoffSession %1").arg(s->id));
            return;
        }
        if (fdCount > 0 && !sendFds(hfd, fds, fdCount, 5000)) {
            abortHandoff(QStringLiteral("failed to send SCM_RIGHTS fds for %1").arg(s->id));
            return;
        }
        for (qsizetype off = 0; off < replay.size(); off += kReplayChunkSize) {
            const qsizetype chunkLen = std::min(kReplayChunkSize, replay.size() - off);
            const QByteArray rFrame = encodeFrame(FrameType::HandoffReplay, replay.constData() + off, chunkLen);
            if (!writeAllFd(hfd, rFrame.constData(), rFrame.size(), 5000)) {
                abortHandoff(QStringLiteral("failed to send HandoffReplay for %1").arg(s->id));
                return;
            }
        }
    }

    flushDirtyTasks();  // the new daemon may reload tasks from their files
    // It doesn't know the waits in line for checks: what they've waited so
    // far goes in the items now. (An aborted handoff counts on from here.)
    const QList<CheckWait> waits = m_checkWaits.values();
    for (const CheckWait& w : waits) checkWaitsSave(w.root, w.item);
    const QByteArray stateFrame = encodeJsonFrame(FrameType::HandoffState, serializeHandoffState());
    if (!writeAllFd(hfd, stateFrame.constData(), stateFrame.size(), 5000)) {
        abortHandoff(QStringLiteral("failed to send HandoffState"));
        return;
    }

    const QByteArray endFrame = encodeFrame(FrameType::HandoffEnd);
    if (!writeAllFd(hfd, endFrame.constData(), endFrame.size(), 5000)) {
        abortHandoff(QStringLiteral("failed to send HandoffEnd"));
        return;
    }

    // Wait for HandoffCommit before releasing anything!
    Frame commit;
    if (!readFrameExactFd(hfd, commit, 5000) || commit.type != FrameType::HandoffCommit) {
        abortHandoff(QStringLiteral("did not receive HandoffCommit"));
        return;
    }

    // Point of no return: stop accepting new connections and unlink sockets first
    // so the new daemon can immediately bind them upon receiving HandoffAck.
    m_handedOver = true;  // before anything below is answered
    m_idleTimer.stop();
    m_exitedPruneTimer.stop();
    m_proofDirTimer.stop();
    // Killed here; the new daemon starts them again (HandoffState.checks).
    if (m_proofAgain) m_proofAgain->stopAll(QStringLiteral("Cortland restarted before it finished"));
    if (m_verify) m_verify->stopAll(QStringLiteral("cortlandd upgrading"));
    failAllWaiters(QStringLiteral("cortlandd upgrading"));
    stopControlSockets();
    if (m_approvalDesk) m_approvalDesk->drainAll();
    failPendingForwards(QStringLiteral("cortlandd upgrading"), false);
    m_checkWaits.clear();  // the items' files are the new daemon's from here
    m_windows.clear();
    m_lastActiveWindowToken.clear();
    if (m_acceptNotifier) {
        m_acceptNotifier->setEnabled(false);
        delete m_acceptNotifier;
        m_acceptNotifier = nullptr;
    }
    if (m_listenFd >= 0) {
        ::close(m_listenFd);
        m_listenFd = -1;
        ::unlink(QFile::encodeName(m_socketPath).constData());
    }

    // Disconnect all other attached clients so they transparently reconnect to the new daemon.
    const QList<DaemonClient*> others = m_clients.values();
    for (DaemonClient* other : others) {
        if (other == client) continue;
        m_clients.remove(other);
        other->disconnect(this);
        other->closeNow();
        delete other;
    }

    // Release every session's PTY without killing children.
    const QList<DaemonSession*> sessions = m_sessions.values();
    m_sessions.clear();
    for (DaemonSession* s : sessions) {
        s->attachments.clear();
        if (s->pty) {
            s->pty->disconnect();
            s->pty->release();
        }
        delete s;
    }

    const QByteArray ackFrame = encodeJsonFrame(FrameType::HandoffAck, {{QStringLiteral("ok"), true}});
    writeAllFd(hfd, ackFrame.constData(), ackFrame.size(), 3000);
    m_handoffInProgress = false;
    client->closeNow();

    logMessage(QStringLiteral("cortlandd"),
               QStringLiteral("handoff complete; exiting old daemon (build %1)").arg(m_buildId));
    emit handoffComplete();
}

void DaemonServer::onSessionOutput(const QString& sessionId, const QByteArray& data) {
    DaemonSession* s = m_sessions.value(sessionId, nullptr);
    if (!s || data.isEmpty()) return;
    s->replay.append(data);
    s->pasteMode.feed(data);
    s->totalOutputBytes += quint64(data.size());
    s->lastOutputMs = QDateTime::currentMSecsSinceEpoch();
    for (const StreamScanner::Event& ev : s->scanner.feed(data)) {
        if (ev.kind == StreamScanner::Event::AgentToken) s->agentToken(ev.value);
    }
    // No pane reads this session's output, so nothing else would see a worker
    // waiting at the folder-trust prompt before its hooks start.
    if (s->paneless && s->agent && !s->agent->hookAuthoritative()) s->agent->watchPromptBeforeHooks(data);
    checkOutputWaiters(sessionId, data);
    if (!s->attachments.isEmpty()) {
        const QByteArray encoded = encodeFrame(FrameType::Output, data);
        const QList<PtyAttachment> atts = s->attachments;
        for (const PtyAttachment& a : atts) {
            if (a.client && !a.client->isClosed()) a.client->sendRaw(encoded);
        }
    }
}

void DaemonServer::onSessionExited(const QString& sessionId, int exitCode) {
    DaemonSession* s = m_sessions.value(sessionId, nullptr);
    if (!s) return;
    if (s->agent) s->agent->processExited(s->isWorker());
    if (s->isSandboxed()) publishConversations(s, true);
    s->closeProxy();
    dropChecks(s, true);
    onWorkerSessionExited(s, exitCode);
    agentWorkSoon();
    resolveOutputWaitersOnClose(sessionId);
    if (s->meta.value(QStringLiteral("headless")).toBool()) {
        // No pane hears the exit: the windows' Agents inbox does.
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("session_exited")},
                        {QStringLiteral("sessionId"), sessionId},
                        {QStringLiteral("paneId"), s->paneId()},
                        {QStringLiteral("exitCode"), exitCode}});
    }
    bool notifiedAny = false;
    if (!s->attachments.isEmpty()) {
        const QByteArray encoded = encodeExited(exitCode);
        const QList<PtyAttachment> atts = s->attachments;
        for (const PtyAttachment& a : atts) {
            if (a.client && !a.client->isClosed()) {
                a.client->sendRaw(encoded);
                a.client->setAttachedSessionId({});
                notifiedAny = true;
            }
        }
    }
    if (notifiedAny && !keptForRisk(s)) {
        destroySession(sessionId, false);
        return;
    }
    s->attachments.clear();
    s->sizeOwnerWindowToken.clear();
    // No client attached (any more): retain the replay buffer and exit code (bounded by
    // TTL and cap) so a relaunched window can inspect the final output and
    // exit status instead of spawning a fresh shell.
    if (m_exitedRetentionMs <= 0 || m_maxRetainedExited <= 0) {
        destroySession(sessionId, false);
        return;
    }
    s->exited = true;
    s->promptScreen.reset();
    s->exitCode = exitCode;
    s->exitedAtMs = QDateTime::currentMSecsSinceEpoch();
    if (s->pty) {
        s->pty->disconnect();
        delete s->pty;
        s->pty = nullptr;
    }
    queueDrafterGone(s->paneId());
    queueNewLeadGone(s->paneId());
    agentChanged(s);
    pruneExitedSessions();
    scheduleExitedPrune();
    updateIdleTimer();
}

void DaemonServer::tidyProofDirs() {
    for (const DaemonSession* s : std::as_const(m_sessions)) proofdir::keep(s->proofDir());
    proofdir::pruneOld();
    tidyProofFiles();
    QStringList live;
    for (const DaemonSession* s : std::as_const(m_sessions)) live << s->paneId();
    sandboxsessions::tidy(panelaunch::sandboxSessionsBase(), live);
    QStringList roots;
    for (const DaemonSession* s : std::as_const(m_sessions))
        if (s->isSandboxed() && !s->exited) roots << s->sandboxRoot();
    codexsandbox::tidy(panelaunch::sandboxAgentsBase(), roots);
    groksandbox::tidy(panelaunch::sandboxAgentsBase(), roots);
}

void DaemonServer::publishConversations(const DaemonSession* s, bool closing) {
    sandboxsessions::publishPane(panelaunch::sandboxSessionsBase(), s->paneId(), closing);
    codexsandbox::publish(panelaunch::sandboxAgentsBase(), s->sandboxRoot(), closing);
    if (closing) showAgyConversations(s->sandboxRoot(), s->paneId());
}

void DaemonServer::showAgyConversations(const QString& root, const QString& paneId, int tries) {
    if (agysandbox::ended(panelaunch::sandboxAgentsBase(), root, paneId) || tries <= 1) return;
    QTimer::singleShot(500, this, [this, root, paneId, tries] { showAgyConversations(root, paneId, tries - 1); });
}

void DaemonServer::tidyProofFiles() {
    QSet<QString> live;
    auto keep = [&live](const QString& paneId, const QJsonObject& proof) {
        const QString dir = prooffiles::directory(paneId, qint64(proof.value(QStringLiteral("atMs")).toInteger(0)));
        if (!dir.isEmpty()) live.insert(dir);
    };
    for (auto it = m_paneProofs.cbegin(); it != m_paneProofs.cend(); ++it) keep(it.key(), it.value());
    for (const QJsonObject& e : std::as_const(m_keptProofs))
        keep(e.value(QStringLiteral("paneId")).toString(), e.value(QStringLiteral("proof")).toObject());
    // A worker's row goes with its pane; what's kept then is above.
    for (const taskboard::Task& t : std::as_const(m_tasks))
        for (const taskboard::Worker& w : t.workers)
            if (findSessionByPaneId(w.paneId)) keep(w.paneId, w.proof);
    // Ones the cortlandd before this one took are this one's now.
    for (const QString& dir : std::as_const(live)) m_proofFiles.track(dir);
    m_proofFiles.tidy(live);
}

void DaemonServer::pruneExitedSessions() {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QList<DaemonSession*> exited;
    for (DaemonSession* s : m_sessions) {
        if (s->exited) exited << s;
    }
    std::sort(exited.begin(), exited.end(), [](const DaemonSession* a, const DaemonSession* b) {
        return a->exitedAtMs < b->exitedAtMs;
    });
    QStringList toRemove;
    for (DaemonSession* s : exited) {
        if (now - s->exitedAtMs >= m_exitedRetentionMs) toRemove << s->id;
    }
    int remaining = int(exited.size()) - int(toRemove.size());
    for (DaemonSession* s : exited) {
        if (remaining <= m_maxRetainedExited) break;
        if (toRemove.contains(s->id)) continue;
        toRemove << s->id;
        --remaining;
    }
    for (const QString& id : toRemove) destroySession(id, false);
    scheduleExitedPrune();
}

void DaemonServer::scheduleExitedPrune() {
    qint64 earliest = -1;
    for (const DaemonSession* s : m_sessions) {
        if (!s->exited) continue;
        if (earliest < 0 || s->exitedAtMs < earliest) earliest = s->exitedAtMs;
    }
    if (earliest < 0) {
        m_exitedPruneTimer.stop();
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 waitMs = std::max<qint64>(1, (earliest + m_exitedRetentionMs) - now);
    m_exitedPruneTimer.start(int(std::min<qint64>(waitMs, INT_MAX)));
}

void DaemonServer::destroySession(const QString& sessionId, bool terminateProcess) {
    const QString sid = sessionId;
    DaemonSession* s = m_sessions.take(sid);
    if (!s) return;
    const QString pid = s->paneId();
    setMailHeld(s, false);  // its mail goes with it; its pane may stay open
    // Closed or stopped in the middle of a tool: its line goes, and a test run
    // that was going has no known length.
    noteActivity(s, s->activity.ended());
    dropChecks(s, true);
    m_checks.remove(pid);
    m_windowTurns.remove(pid);
    if (m_risk) m_risk->forget(sid);
    m_riskRoots.remove(sid);
    resolveStatusWaiters(sid, {}, true);
    resolveOutputWaitersOnClose(sid);
    m_lastAgentEvent.remove(pid);
    forgetSessionInTabLayouts(sid);
    for (const PtyAttachment& a : std::as_const(s->attachments)) {
        if (a.client && a.client->attachedSessionId() == sid) a.client->setAttachedSessionId({});
    }
    s->attachments.clear();
    if (terminateProcess && s->pty) s->pty->terminate();
    s->closeProxy();
    if (terminateProcess && s->isSandboxed()) publishConversations(s, true);
    // Its pty's exit signal goes with it: a worker that hadn't exited sends
    // no exit event, so a queue item it worked on is told here (before its
    // task's pane mapping is forgotten).
    const bool silent = !s->exited && !m_shuttingDown;
    if (!m_shuttingDown) keepProofOf(s);
    delete s;
    if (silent) {
        queueWorkerSessionGone(pid);
        queueDrafterGone(pid);
        queueNewLeadGone(pid);
    }
    forgetPaneTaskState(pid);
    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("session_closed")},
                    {QStringLiteral("sessionId"), sid},
                    {QStringLiteral("paneId"), pid}});
    updateIdleTimer();
}

void DaemonServer::detachPtyClient(DaemonClient* client) {
    if (!client) return;
    const QString sid = client->attachedSessionId();
    client->setAttachedSessionId({});
    if (sid.isEmpty()) return;
    DaemonSession* s = m_sessions.value(sid, nullptr);
    if (!s) return;
    const QString tok = client->windowToken();
    if (!s->removeAttachment(client)) return;
    if (!s->turnsHere && ownsChecks(s)) takeUpTurns();
    if (s->attachments.isEmpty()) {
        s->sizeOwnerWindowToken.clear();
        return;
    }
    const bool lostOwner =
        (!tok.isEmpty() && tok == s->sizeOwnerWindowToken && !s->findAttachmentByWindow(tok)) ||
        s->sizeOwnerWindowToken.isEmpty();
    if (lostOwner) {
        fallbackSizeOwner(s);
    }
}

void DaemonServer::promoteSizeOwner(DaemonSession* session, const QString& windowToken, DaemonClient* fallbackClient,
                                    bool forceApply) {
    if (!session || session->exited || !session->pty) return;
    const PtyAttachment* att = !windowToken.isEmpty() ? session->findAttachmentByWindowConst(windowToken) : nullptr;
    if (!att && fallbackClient) att = session->findAttachmentConst(fallbackClient);
    if (!att) return;

    const bool hadHandoff = !session->handoffSizeOwnerToken.isEmpty();
    const bool ownerChanged = (session->sizeOwnerWindowToken != windowToken) || hadHandoff;
    session->handoffSizeOwnerToken.clear();
    session->sizeOwnerWindowToken = windowToken;

    if (!ownerChanged && !forceApply) return;

    if (att->cols > 0 && att->rows > 0) {
        const bool same = att->cols == session->lastCols && att->rows == session->lastRows &&
                          att->pixelWidth == session->lastPixelWidth && att->pixelHeight == session->lastPixelHeight;
        session->lastCols = att->cols;
        session->lastRows = att->rows;
        session->lastPixelWidth = att->pixelWidth;
        session->lastPixelHeight = att->pixelHeight;
        session->pty->resize(att->cols, att->rows, att->pixelWidth, att->pixelHeight);
        if (same) session->pty->sendWinch();
    }
    pushSessionSize(session);
}

void DaemonServer::fallbackSizeOwner(DaemonSession* session) {
    if (!session || session->exited || !session->pty || session->attachments.isEmpty()) return;
    const PtyAttachment* best = nullptr;
    qint64 bestMs = -1;
    for (const PtyAttachment& a : std::as_const(session->attachments)) {
        if (!a.client || a.client->isClosed()) continue;
        qint64 score = a.lastActiveMs;
        if (const WindowAttachment* w = findWindowByTokenConst(a.windowToken)) {
            score = std::max(score, w->lastActiveMs);
        }
        if (!best || score > bestMs) {
            best = &a;
            bestMs = score;
        }
    }
    if (!best) return;
    promoteSizeOwner(session, best->windowToken, best->client, /*forceApply=*/true);
    if (session->attachments.size() < 2) pushSessionSize(session, /*force=*/true);
}

void DaemonServer::scheduleHandoffSizeOwnerFallback(const QString& sessionId) {
    QTimer::singleShot(1500, this, [this, sessionId] {
        DaemonSession* s = m_sessions.value(sessionId, nullptr);
        if (!s || s->exited || s->handoffSizeOwnerToken.isEmpty() || s->attachments.isEmpty()) return;
        s->handoffSizeOwnerToken.clear();
        fallbackSizeOwner(s);
    });
}

void DaemonServer::pushSessionSize(const DaemonSession* session, bool force) {
    if (!session || !hasAttachedWindow()) return;
    // Size ownership only means something with several viewers; a lone
    // window (Step 4a and earlier) never hears about its own size.
    if (!force && session->attachments.size() < 2) return;
    pushStateEvent({
        {QStringLiteral("kind"), QStringLiteral("session_size")},
        {QStringLiteral("sessionId"), session->id},
        {QStringLiteral("cols"), session->lastCols},
        {QStringLiteral("rows"), session->lastRows},
        {QStringLiteral("ownerLabel"), windowLabelForToken(session->sizeOwnerWindowToken)},
        // Lets each window tell whether it is the owner itself (labels of two
        // windows on one host can match); never the token (section 5).
        {QStringLiteral("ownerWindowId"), [&] {
             const WindowAttachment* w = findWindowByTokenConst(session->sizeOwnerWindowToken);
             return w ? w->windowId : QString();
         }()},
    });
}

void DaemonServer::updateIdleTimer() {
    const bool hasApprovals = m_approvalDesk && m_approvalDesk->count() > 0;
    if (m_sessions.isEmpty() && m_clients.isEmpty() && !hasApprovals && checksIdle()) {
        if (m_idleTimeoutMs > 0 && !m_idleTimer.isActive()) m_idleTimer.start(m_idleTimeoutMs);
    } else {
        m_idleTimer.stop();
    }
}

QString DaemonServer::generateSessionId() const {
    for (int i = 0; i < 16; ++i) {
        const QString id = QUuid::createUuid().toString(QUuid::Id128).left(16);
        if (!m_sessions.contains(id)) return id;
    }
    return QUuid::createUuid().toString(QUuid::Id128);
}

} // namespace cortlandd
