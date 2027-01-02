#include "daemonserver.h"
#include "daemonqueue_p.h"
#include "proof.h"
#include "agysandbox.h"
#include "groksandbox.h"
#include "keptproof.h"

#include "riskalarm.h"

#include "agentmail.h"
#include "agentstate.h"
#include "approvals.h"
#include "config.h"
#include "ipcserver.h"
#include "panenames.h"
#include "ptyprocess.h"
#include "panelaunch.h"
#include "sandbox.h"
#include "sandboxsessions.h"
#include "shellintegration.h"
#include "verify.h"
#include "weblink.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimeZone>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace cortlandd {
namespace {

QJsonObject ipcOk(const QJsonObject& result = {}) {
    QJsonObject r{{QStringLiteral("ok"), true}};
    if (!result.isEmpty()) r[QStringLiteral("result")] = result;
    return r;
}

QJsonObject ipcFail(const QString& error, bool noWindow = false) {
    QJsonObject r{{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}};
    if (noWindow) r[QStringLiteral("no_window")] = true;
    return r;
}

QString isoNow(const QDateTime& at = QDateTime::currentDateTimeUtc()) {
    return at.toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
}

bool isUuid(const QString& s) {
    static const QRegularExpression re(
        QStringLiteral("^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$"));
    return re.match(s).hasMatch();
}

std::optional<telemetry::TranscriptUsage> usageFrom(const QVariantMap& m) {
    if (m.isEmpty()) return std::nullopt;
    return telemetry::TranscriptUsage::fromJson(QJsonObject::fromVariantMap(m));
}

QByteArray keyBytes(const QString& key) {
    const QString k = key.toLower();
    if (k == QLatin1String("enter") || k == QLatin1String("return")) return QByteArrayLiteral("\r");
    if (k == QLatin1String("tab")) return QByteArrayLiteral("\t");
    if (k == QLatin1String("escape") || k == QLatin1String("esc")) return QByteArrayLiteral("\x1b");
    if (k == QLatin1String("backspace")) return QByteArrayLiteral("\x7f");
    if (k == QLatin1String("ctrl-c") || k == QLatin1String("control-c")) return QByteArrayLiteral("\x03");
    if (k == QLatin1String("ctrl-d") || k == QLatin1String("control-d")) return QByteArrayLiteral("\x04");
    if (k == QLatin1String("up")) return QByteArrayLiteral("\x1b[A");
    if (k == QLatin1String("down")) return QByteArrayLiteral("\x1b[B");
    if (k == QLatin1String("right")) return QByteArrayLiteral("\x1b[C");
    if (k == QLatin1String("left")) return QByteArrayLiteral("\x1b[D");
    return {};
}

bool isControlSocketAlive(const QString& path) {
    const QByteArray encoded = QFile::encodeName(path);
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

QJsonArray pendingApprovalsJson(const ApprovalDesk* desk) {
    QJsonArray out;
    if (!desk) return out;
    for (const QVariant& v : desk->pending()) {
        out.append(QJsonObject::fromVariantMap(v.toMap()));
    }
    return out;
}

QString normalizeApprovalMode(const QString& raw) {
    const QString m = raw.trimmed();
    if (m == QLatin1String("ask") || m == QLatin1String("auto") ||
        m == QLatin1String("review") || m == QLatin1String("bypass")) {
        return m;
    }
    return {};
}

QString sanitizeWindowLabel(const QString& raw) {
    QString out;
    out.reserve(std::min<qsizetype>(raw.size(), 64));
    for (const QChar c : raw) {
        const ushort u = c.unicode();
        if (u < 0x20 || u == 0x7f) continue;
        out.append(c);
        if (out.size() >= 64) break;
    }
    out = out.trimmed();
    if (out.size() > 64) out.truncate(64);
    return out.isEmpty() ? QStringLiteral("another window") : out;
}

// Writes one approval-mode word atomically inside shellintegration::baseDirectory().
// Only used in remote-managed mode; never writes outside baseDirectory or through a symlink.
void writeManagedApprovalModeFile(const QString& mode, const QString& fileName) {
    if (fileName != QLatin1String("approval-mode") && fileName != QLatin1String("approval-mode-sandbox")) return;
    const QString dir = QDir::cleanPath(shellintegration::baseDirectory());
    if (dir.isEmpty()) return;
    const QString path = QDir(dir).filePath(fileName);
    if (QFileInfo(path).absolutePath() != QDir::cleanPath(QFileInfo(dir).absoluteFilePath())) return;
    QFile existing(path);
    if (!QFileInfo(path).isSymLink() && existing.open(QIODevice::ReadOnly) &&
        existing.readAll().trimmed() == mode.toUtf8()) {
        return;
    }
    existing.close();
    if (QFileInfo(path).isSymLink()) QFile::remove(path);
    QDir().mkpath(dir);
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return;
    f.write(mode.toUtf8() + "\n");
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    f.commit();
}

QString readManagedApprovalModeFile(const QString& fileName) {
    if (fileName != QLatin1String("approval-mode") && fileName != QLatin1String("approval-mode-sandbox")) return {};
    const QString path = QDir(shellintegration::baseDirectory()).filePath(fileName);
    if (QFileInfo(path).isSymLink()) return {};
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return normalizeApprovalMode(QString::fromUtf8(f.readAll()));
}

} // namespace

void DaemonServer::initStateSubsystem() {
    initChecks();
    m_approvalDesk = new ApprovalDesk(this);
    m_approvalDesk->setSandboxResolver([this](const QString& paneId) -> QString {
        if (DaemonSession* s = findSessionByPaneId(paneId); s && s->isSandboxed()) return s->sandboxRoot();
        return {};
    });
    m_approvalDesk->setWorktreeResolver([this](const QString& paneId) -> QString {
        if (DaemonSession* s = findSessionByPaneId(paneId)) {
            if (!s->meta.value(QStringLiteral("worktreeBranch")).toString().isEmpty()) return s->currentCwd();
        }
        return {};
    });
    m_approvalDesk->setProofDirResolver([this](const QString& paneId) -> QString {
        const DaemonSession* s = findSessionByPaneId(paneId);
        return s && !s->exited ? s->proofDir() : QString();
    });
    m_approvalDesk->setProjectResolver([this](const QString& paneId) -> approval::Project {
        const DaemonSession* s = findSessionByPaneId(paneId);
        if (!s || s->exited) return {};
        if (s->isSandboxed()) return {true, {}};
        approval::Project project{false, {approval::projectRoot(s->currentCwd())}};
        // A queue item's worker and reviewer are told to save evidence in its
        // folder, in the main checkout. Not through a link: that could lead
        // anywhere (as when the folder is made).
        if (const taskboard::Task* t = taskOfWorkerConst(paneId); t && isQueueLead(t->leadPane) && !t->queueItem.isEmpty()) {
            const QString evidence = queue::evidenceDir(queue::queueDir(queueRootOf(t->leadPane)), t->queueItem);
            if (!QFileInfo(evidence).isSymLink()) project.roots << evidence;
        }
        return project;
    });

    connect(m_approvalDesk, &ApprovalDesk::decision, this,
            [this](int id, const QString& paneId, const QString& path, const QString& dec) {
                QJsonObject ev{{QStringLiteral("type"), QStringLiteral("diff")},
                               {QStringLiteral("path"), path},
                               {QStringLiteral("decision"), dec},
                               {QStringLiteral("at"), isoNow()}};
                if (id > 0) ev[QStringLiteral("id")] = id;
                // Not pane_id: a pane-filtered subscriber gets no diff events
                // (protocol §4.1).
                if (!paneId.isEmpty()) ev[QStringLiteral("approval_pane_id")] = paneId;
                broadcastIpcEvent(ev);
                QJsonObject stateEv{{QStringLiteral("kind"), QStringLiteral("diff")},
                                    {QStringLiteral("id"), id},
                                    {QStringLiteral("paneId"), paneId},
                                    {QStringLiteral("path"), path},
                                    {QStringLiteral("decision"), dec}};
                if (!m_currentApprovalResolverLabel.isEmpty()) {
                    stateEv[QStringLiteral("resolvedBy")] = m_currentApprovalResolverLabel;
                }
                pushStateEvent(stateEv);
            });
    connect(m_approvalDesk, &ApprovalDesk::parkedChanged, this, [this](const QString& paneId, bool parked) {
        if (DaemonSession* s = findSessionByPaneId(paneId); s && s->agent) {
            s->agent->approvalParked(parked);
        }
    });
    connect(m_approvalDesk, &ApprovalDesk::pendingChanged, this, [this] {
        pushApprovalsChanged();
        updateIdleTimer();
    });
    connect(m_approvalDesk, &ApprovalDesk::sessionAutoApproveChanged, this, [this] {
        applyConfig();
        pushApprovalsChanged();
        pushApprovalModeEvent(m_currentApprovalResolverLabel, /*force=*/m_explicitModeChange, m_currentModeChanger);
    });
}

void DaemonServer::applyRemoteApprovalMode(const QString& mode, const QString& sandboxMode) {
    if (!m_remoteManaged) return;
    bool changed = false;
    const QString normMode = normalizeApprovalMode(mode);
    if (!normMode.isEmpty()) {
        m_remoteApprovalMode = normMode;
        writeManagedApprovalModeFile(normMode, QStringLiteral("approval-mode"));
        changed = true;
    }
    const QString normSandbox = normalizeApprovalMode(sandboxMode);
    if (!normSandbox.isEmpty()) {
        m_remoteSandboxApprovalMode = normSandbox;
        writeManagedApprovalModeFile(normSandbox, QStringLiteral("approval-mode-sandbox"));
        changed = true;
    }
    if (changed) applyConfig();
}

void DaemonServer::applyConfig() {
    if (!m_approvalDesk) return;
    const QVariantMap a = m_config ? m_config->section(QStringLiteral("approval")) : QVariantMap{};
    const QString configMode = (m_remoteManaged && !m_remoteApprovalMode.isEmpty())
                                   ? m_remoteApprovalMode
                                   : (m_config ? m_config->approvalMode() : QStringLiteral("ask"));
    const QString mode = ApprovalDesk::effectiveMode(configMode, m_approvalDesk->sessionAutoApprove());
    approval::Policy policy;
    policy.global = approval::globalFor(mode);
    for (const QVariant& v : a.value(QStringLiteral("auto_allow")).toList()) policy.autoAllow << v.toString();
    for (const QVariant& v : a.value(QStringLiteral("always_ask")).toList()) policy.alwaysAsk << v.toString();
    policy.worktreeAutoApprove = a.value(QStringLiteral("worktree_auto_approve")).toBool();
    policy.sandboxAutoApprove = m_config ? m_config->sandboxAutoApprove() : true;
    m_approvalDesk->setPolicy(policy);
    // A window's explicit change is announced (with changedBy) by its caller.
    if (!m_explicitModeChange) pushApprovalModeEvent(QString(), /*force=*/false);
    m_approvalDesk->setContextLines(
        m_config ? m_config->value(QStringLiteral("diff"), QStringLiteral("context_lines"), 3).toInt() : 3);
    if (!m_config) return;
    // The line that would allow each may be another now.
    for (const DaemonSession* s : std::as_const(m_sessions))
        if (!s->refusedHosts.isEmpty()) refusedHostsChanged(s->id);
    if (m_risk) m_risk->setEnabled(m_config->alarmEnabled());

    m_rates = telemetry::defaultRates();
    const QVariantMap overrides = m_config->value(QStringLiteral("telemetry"), QStringLiteral("rates")).toMap();
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it) {
        const QVariantMap r = it.value().toMap();
        telemetry::Rate mr;
        mr.inputPerMTok = r.value(QStringLiteral("input")).toDouble();
        mr.outputPerMTok = r.value(QStringLiteral("output")).toDouble();
        if (r.contains(QStringLiteral("cache_read"))) mr.cacheReadPerMTok = r.value(QStringLiteral("cache_read")).toDouble();
        m_rates.insert(it.key(), mr);
    }
    // [queue] enabled read live: turned on in Preferences, the open tasks'
    // queues load now, as at startup; requests check the flag each time.
    queueLoadTaskRoots();
    queueLookForQueues();
}

bool DaemonServer::startControlSockets() {
    if (m_controlSocketPath.isEmpty()) return true;
    stopControlSockets();
    if (QFileInfo::exists(m_controlSocketPath) && isControlSocketAlive(m_controlSocketPath)) {
        m_lastError =
            QStringLiteral("control socket %1 already has a live listener; not taking over").arg(m_controlSocketPath);
        logMessage(QStringLiteral("cortlandd"), m_lastError);
        return false;
    }
    if (!m_config) {
        m_config = new Config(m_configPath, this, /*createIfMissing=*/!m_remoteManaged);
        connect(m_config, &Config::changed, this, &DaemonServer::applyConfig);
        connect(m_config, &Config::changed, m_verify, &VerifyModel::reloadAll);
        connect(m_config, &Config::changed, this, &DaemonServer::queueConfigChanged);
        if (m_remoteManaged) {
            if (m_remoteApprovalMode.isEmpty()) {
                m_remoteApprovalMode = readManagedApprovalModeFile(QStringLiteral("approval-mode"));
            }
            if (m_remoteSandboxApprovalMode.isEmpty()) {
                m_remoteSandboxApprovalMode = readManagedApprovalModeFile(QStringLiteral("approval-mode-sandbox"));
            }
        }
        applyConfig();
    }

    m_controlServer = new IpcServer(m_controlSocketPath, this, false);
    connect(m_controlServer, &IpcServer::request, this, &DaemonServer::handleControlRequest);
    if (!m_controlServer->listen()) {
        m_lastError = QStringLiteral("control socket listen failed on %1").arg(m_controlSocketPath);
        delete m_controlServer;
        m_controlServer = nullptr;
        return false;
    }

    if (!m_sandboxControlSocketPath.isEmpty()) {
        m_sandboxControlServer = new IpcServer(m_sandboxControlSocketPath, this, true);
        connect(m_sandboxControlServer, &IpcServer::request, this, &DaemonServer::handleControlRequest);
        if (!m_sandboxControlServer->listen()) {
            logMessage(QStringLiteral("cortlandd"),
                       QStringLiteral("warning: sandbox control socket listen failed on %1").arg(m_sandboxControlSocketPath));
            delete m_sandboxControlServer;
            m_sandboxControlServer = nullptr;
        }
    }
    logMessage(QStringLiteral("cortlandd"), QStringLiteral("control socket listening on %1").arg(m_controlSocketPath));
    return true;
}

void DaemonServer::stopControlSockets() {
    m_subscribers.clear();
    for (const StatusWaiter& w : m_statusWaiters) {
        if (w.timer) w.timer->stop();
    }
    m_statusWaiters.clear();
    if (m_sandboxControlServer) {
        delete m_sandboxControlServer;
        m_sandboxControlServer = nullptr;
    }
    if (m_controlServer) {
        delete m_controlServer;
        m_controlServer = nullptr;
    }
}

void DaemonServer::connectSessionAgent(DaemonSession* session) {
    if (!session || !session->agent) return;
    const QString sid = session->id;
    connect(session->agent, &AgentStateDetector::stateChanged, this, [this, sid](AgentStateDetector::State) {
        if (DaemonSession* changed = m_sessions.value(sid, nullptr)) {
            changed->waitsAtPrompt = false;
            // No agent any more: nothing asks for its screen.
            if (changed->agent && changed->agent->state() == AgentStateDetector::Idle) changed->promptScreen.reset();
        }
        onSessionAgentStateChanged(sid);
        // What it was doing goes with its turn, or once it needs the person.
        DaemonSession* s = m_sessions.value(sid, nullptr);
        agentChanged(s);
        if (!s || !s->agent || s->agent->state() == AgentStateDetector::Working) return;
        if (s->agent->state() == AgentStateDetector::Ready) {
            s->activity.asked();
            noteActivity(s, {});
        } else {
            noteActivity(s, s->activity.ended());
        }
    });
    session->onHostRefused = [this, sid] { refusedHostsChanged(sid); };
}

QJsonArray DaemonServer::describeRefused(const RefusedHosts& refused, const QStringList& paneHosts,
                                         const QString& workspace, const QString& gitCommonDir) const {
    const QList<Sandbox::Profile> profiles = Sandbox::parseProfiles(m_config ? m_config->sandboxProfiles() : QVariantList{});
    // As panelaunch::prepare matches it.
    const Sandbox::Profile* profile = Sandbox::matchProfile(
        profiles, workspace, gitCommonDir.isEmpty() ? workspace : QFileInfo(gitCommonDir).absolutePath());
    const auto global = m_config && m_config->sandboxHostsLimited() ? std::optional(m_config->sandboxHosts()) : std::nullopt;
    return Sandbox::describeRefused(refused, paneHosts, global, profile);
}

void DaemonServer::addRefusedHosts(const DaemonSession* s, QJsonObject& to) const {
    if (s->refusedHosts.isEmpty()) return;
    to[QStringLiteral("refused_hosts")] =
        describeRefused(s->refusedHosts, s->sandboxHosts().value_or(QStringList()), s->sandboxRoot(),
                        s->meta.value(QStringLiteral("sandboxGitCommonDir")).toString());
    if (s->refusedHosts.dropped()) to[QStringLiteral("refused_dropped")] = s->refusedHosts.dropped();
}

void DaemonServer::refusedHostsChanged(const QString& sessionId) {
    if (m_refusedToPush.contains(sessionId)) return;
    m_refusedToPush.insert(sessionId);
    QTimer::singleShot(300, this, [this, sessionId] {
        m_refusedToPush.remove(sessionId);
        const DaemonSession* s = m_sessions.value(sessionId, nullptr);
        if (!s || !hasAttachedWindow()) return;
        QJsonObject ev{{QStringLiteral("kind"), QStringLiteral("refused_hosts")},
                       {QStringLiteral("sessionId"), sessionId},
                       {QStringLiteral("paneId"), s->paneId()}};
        addRefusedHosts(s, ev);
        pushStateEvent(ev);
    });
}

void DaemonServer::onSessionAgentStateChanged(const QString& sessionId) {
    DaemonSession* s = m_sessions.value(sessionId, nullptr);
    if (!s || !s->agent) return;
    const QString pid = s->paneId();
    const QString state = s->agent->stateName();
    const QString previous = m_lastAgentEvent.value(pid).value(QStringLiteral("state")).toString();
    // A new turn: a plain pane's proof was for the one before.
    if (m_paneProofs.contains(pid) && proof::startsTurn(previous, state, s->agent->hookAuthoritative())) {
        m_paneProofs.remove(pid);
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("proof")},
                        {QStringLiteral("paneId"), pid},
                        {QStringLiteral("proof"), QJsonObject()}});
    }

    QJsonObject ev{{QStringLiteral("type"), QStringLiteral("agent_state")},
                   {QStringLiteral("pane_id"), pid},
                   {QStringLiteral("state"), state},
                   {QStringLiteral("at"), isoNow(s->agent->changedAt())}};
    if (!s->tabId().isEmpty()) ev[QStringLiteral("tab_id")] = s->tabId();
    m_lastAgentEvent.insert(pid, ev);
    broadcastIpcEvent(ev);
    resolveStatusWaiters(sessionId, state, false);

    feedTurn(s);
    // A queue worker stopped at a prompt (or went back to work): its runner hears.
    if (!s->exited && isQueueLead(m_parentOf.value(pid)))
        queueWorkerEvent(pid, {{QStringLiteral("type"), QStringLiteral("agent_state")}, {QStringLiteral("state"), state}});

    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("agent_state")},
                    {QStringLiteral("sessionId"), sessionId},
                    {QStringLiteral("paneId"), pid},
                    {QStringLiteral("agentState"), s->agentStateJson()}});
    // No agent any more (its program ended): whatever its box held went with it.
    if (s->agent->state() == AgentStateDetector::Idle) {
        if (s->inputBox.mail()) mailBoxEmptied(pid, true);
        s->inputBox.clear();
    }
    // Mail Cortland just pressed Enter on: the agent starting its turn is
    // what says it was sent. Noted now, as the turn may be over by the
    // outbox's next look.
    if (s->agent->state() == AgentStateDetector::Working) {
        auto box = m_outbox.find(pid);
        OutMail* head = box != m_outbox.end() && !box->isEmpty() ? &box->first() : nullptr;
        if (head && (head->stage == OutMail::Entered || head->stage == OutMail::Clearing) && head->sessionId == sessionId &&
            !head->whileWaiting)
            head->started = true;
        else
            s->inputBox.turnBegan();
    }
    // Mail held while no agent ran here, or while it was busy, goes now.
    // Deferred: delivery feeds the detector, which must not re-enter here.
    if (s->agent->state() != AgentStateDetector::Idle && m_outbox.contains(pid)) {
        QTimer::singleShot(0, this, [this, pid] { flushOutbox(pid); });
    }
}

void DaemonServer::pushApprovalModeEvent(const QString& changedBy, bool force, DaemonClient* except) {
    const QString mode = effectiveApprovalMode();
    const QString sandboxMode = effectiveSandboxApprovalMode();
    const bool changed = mode != m_notifiedApprovalMode || sandboxMode != m_notifiedSandboxApprovalMode;
    m_notifiedApprovalMode = mode;
    m_notifiedSandboxApprovalMode = sandboxMode;
    if ((!changed && !force) || !hasAttachedWindow()) return;
    QJsonObject ev{
        {QStringLiteral("kind"), QStringLiteral("approval_mode")},
        {QStringLiteral("mode"), mode},
        {QStringLiteral("sandboxMode"), sandboxMode},
    };
    if (!changedBy.isEmpty()) ev[QStringLiteral("changedBy")] = changedBy;
    pushStateEventExcept(ev, except);
}

bool DaemonServer::hasAttachedWindow() const {
    for (const WindowAttachment& w : m_windows) {
        if (w.client && !w.client->isClosed()) return true;
    }
    return false;
}

WindowAttachment* DaemonServer::findWindowByClient(DaemonClient* client) {
    if (!client) return nullptr;
    for (WindowAttachment& w : m_windows) {
        if (w.client == client) return &w;
    }
    return nullptr;
}

WindowAttachment* DaemonServer::findWindowByToken(const QString& token) {
    if (token.isEmpty()) return nullptr;
    for (WindowAttachment& w : m_windows) {
        if (w.windowToken == token) return &w;
    }
    return nullptr;
}

const WindowAttachment* DaemonServer::findWindowByTokenConst(const QString& token) const {
    if (token.isEmpty()) return nullptr;
    for (const WindowAttachment& w : m_windows) {
        if (w.windowToken == token) return &w;
    }
    return nullptr;
}

QString DaemonServer::windowLabelForToken(const QString& token) const {
    if (const WindowAttachment* w = findWindowByTokenConst(token)) {
        return w->label.isEmpty() ? QStringLiteral("another window") : w->label;
    }
    return {};
}

QJsonArray DaemonServer::windowsListJson() const {
    QJsonArray arr;
    for (const WindowAttachment& w : m_windows) {
        if (!w.client || w.client->isClosed()) continue;
        arr.append(QJsonObject{
            {QStringLiteral("windowId"), w.windowId},
            {QStringLiteral("label"), w.label},
            {QStringLiteral("remote"), w.remote},
            {QStringLiteral("active"), !m_lastActiveWindowToken.isEmpty() && w.windowToken == m_lastActiveWindowToken},
        });
    }
    return arr;
}

void DaemonServer::pushWindowList() {
    if (!hasAttachedWindow()) return;
    pushStateEvent({
        {QStringLiteral("kind"), QStringLiteral("window_list")},
        {QStringLiteral("windows"), windowsListJson()},
    });
}

DaemonClient* DaemonServer::activeWindowClient(bool preferLocal) const {
    if (!m_lastActiveWindowToken.isEmpty()) {
        if (const WindowAttachment* w = findWindowByTokenConst(m_lastActiveWindowToken);
            w && w->client && !w->client->isClosed()) {
            return w->client;
        }
    }
    const WindowAttachment* best = nullptr;
    for (const WindowAttachment& w : m_windows) {
        if (!w.client || w.client->isClosed()) continue;
        if (!best || w.lastActiveMs > best->lastActiveMs ||
            (preferLocal && w.lastActiveMs == best->lastActiveMs && !w.remote && best->remote)) {
            best = &w;
        }
    }
    return best ? best->client : nullptr;
}

DaemonClient* DaemonServer::localWindowClient() const {
    if (!m_lastActiveWindowToken.isEmpty()) {
        if (const WindowAttachment* w = findWindowByTokenConst(m_lastActiveWindowToken);
            w && !w->remote && w->client && !w->client->isClosed()) {
            return w->client;
        }
    }
    const WindowAttachment* best = nullptr;
    for (const WindowAttachment& w : m_windows) {
        if (w.remote || !w.client || w.client->isClosed()) continue;
        if (!best || w.lastActiveMs > best->lastActiveMs) best = &w;
    }
    return best ? best->client : nullptr;
}

DaemonClient* DaemonServer::windowForSession(const DaemonSession* session, bool preferSizeOwner) const {
    if (!session || session->attachments.isEmpty()) return nullptr;
    if (preferSizeOwner && !session->sizeOwnerWindowToken.isEmpty()) {
        if (const WindowAttachment* w = findWindowByTokenConst(session->sizeOwnerWindowToken);
            w && w->client && !w->client->isClosed()) {
            return w->client;
        }
    }
    const WindowAttachment* best = nullptr;
    bool hasLegacyAttachment = false;
    for (const PtyAttachment& a : session->attachments) {
        if (!a.client || a.client->isClosed()) continue;
        if (a.windowToken.isEmpty()) {
            hasLegacyAttachment = true;
            continue;
        }
        const WindowAttachment* w = findWindowByTokenConst(a.windowToken);
        if (!w || !w->client || w->client->isClosed()) continue;
        if (!best || w->lastActiveMs > best->lastActiveMs) best = w;
    }
    if (best) return best->client;
    if (hasLegacyAttachment) return activeWindowClient(false);
    return nullptr;
}

QString DaemonServer::effectiveApprovalMode() const {
    if (m_remoteManaged && !m_remoteApprovalMode.isEmpty()) return m_remoteApprovalMode;
    return m_config ? m_config->approvalMode() : QStringLiteral("ask");
}

QString DaemonServer::effectiveSandboxApprovalMode() const {
    if (m_remoteManaged && !m_remoteSandboxApprovalMode.isEmpty()) return m_remoteSandboxApprovalMode;
    const bool sessAuto = m_approvalDesk ? m_approvalDesk->sessionAutoApprove() : false;
    const bool sbAuto = m_config ? m_config->sandboxAutoApprove() : true;
    return ApprovalDesk::effectiveMode(effectiveApprovalMode(), sessAuto, sbAuto);
}

void DaemonServer::handleWindowAttach(DaemonClient* client, const QByteArray& payload) {
    const QJsonObject obj = QJsonDocument::fromJson(payload).object();
    const QString presentedToken = obj.value(QStringLiteral("windowToken")).toString().trimmed();
    const bool isRemote = obj.value(QStringLiteral("remote")).toBool(false);
    const bool takeover = !m_disableTakeover && obj.value(QStringLiteral("takeover")).toBool(false);
    const bool multiAttach = !m_disableTakeover && obj.value(QStringLiteral("multiAttach")).toBool(false);
    const QString label = sanitizeWindowLabel(obj.value(QStringLiteral("windowLabel")).toString());
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

    // Prune entries whose control connection already closed (their
    // disconnect may not have been processed yet); fail their forwards now,
    // since onClientDisconnected will no longer find them.
    for (int i = m_windows.size() - 1; i >= 0; --i) {
        if (m_windows[i].client && !m_windows[i].client->isClosed()) continue;
        const QString tok = m_windows[i].windowToken;
        m_windows.removeAt(i);
        failPendingForwardsForWindow(tok, QStringLiteral("Window disconnected"), m_windows.isEmpty());
    }

    bool displacedPrevious = false;
    QJsonObject previousWindow;
    bool replacedSameWindow = false;
    QString existingWindowId;
    const bool hadOtherWindows = !m_windows.isEmpty();

    if (WindowAttachment* same = findWindowByToken(presentedToken)) {
        // Same window reconnecting (e.g. after laptop sleep while the stale
        // remote bridge connection is still open): replace the old client.
        replacedSameWindow = true;
        existingWindowId = same->windowId;
        if (same->client && same->client != client) {
            DaemonClient* stale = same->client;
            same->client = nullptr;
            stale->setWindowClient(false);
            stale->closeNow();
        }
        same->client = client;
        same->label = label;
        same->remote = isRemote;
        same->attachedAtMs = nowMs;
        same->acked = false;
    } else if (!m_windows.isEmpty()) {
        if (takeover) {
            // Pick primary previous window label for the ack notice.
            const WindowAttachment* primaryPrev = findWindowByTokenConst(m_lastActiveWindowToken);
            if (!primaryPrev) primaryPrev = &m_windows.first();
            previousWindow = QJsonObject{
                {QStringLiteral("label"), primaryPrev->label.isEmpty() ? QStringLiteral("another window") : primaryPrev->label},
                {QStringLiteral("remote"), primaryPrev->remote},
            };

            const QList<WindowAttachment> oldWindows = m_windows;
            m_windows.clear();
            m_lastActiveWindowToken.clear();
            QSet<QString> displacedTokens;

            // 1. Notify every displaced window first and flush before closing.
            for (const WindowAttachment& oldWin : oldWindows) {
                if (!oldWin.windowToken.isEmpty()) displacedTokens.insert(oldWin.windowToken);
                if (oldWin.client && oldWin.client != client && !oldWin.client->isClosed()) {
                    oldWin.client->sendJson(FrameType::StateEvent, {
                        {QStringLiteral("kind"), QStringLiteral("window_displaced")},
                        {QStringLiteral("by"), QJsonObject{
                            {QStringLiteral("label"), label},
                            {QStringLiteral("remote"), isRemote},
                        }},
                        {QStringLiteral("atMs"), nowMs},
                    });
                    oldWin.client->setWindowClient(false);
                    oldWin.client->closeWhenFlushed();
                }
            }

            // 2. Fail any in-flight forwards owned by displaced windows.
            failPendingForwards(QStringLiteral("Window displaced by takeover"), false, true);

            // 3. Detach and close PTY connections bound to displaced windows (or
            //    legacy PTY connections with no windowToken). Sessions stay live.
            const QList<DaemonClient*> clients = m_clients.values();
            for (DaemonClient* c : clients) {
                if (!c || c == client || c->isClosed() || c->isWindowClient()) continue;
                const QString sid = c->attachedSessionId();
                if (sid.isEmpty()) continue;
                const QString ctok = c->windowToken();
                if (ctok.isEmpty() || displacedTokens.contains(ctok)) {
                    detachPtyClient(c);
                    c->closeNow();
                }
            }
            displacedPrevious = true;
        } else if (!multiAttach) {
            const WindowAttachment* existing = findWindowByTokenConst(m_lastActiveWindowToken);
            if (!existing) existing = &m_windows.first();
            QJsonObject rej{
                {QStringLiteral("ok"), false},
                {QStringLiteral("already_attached"), true},
                {QStringLiteral("error"), QStringLiteral("Another window is already attached")},
            };
            if (!m_disableTakeover) {
                rej[QStringLiteral("supportsTakeover")] = true;
                rej[QStringLiteral("supportsMultiAttach")] = true;
                rej[QStringLiteral("attachedWindow")] = QJsonObject{
                    {QStringLiteral("label"), existing->label.isEmpty() ? QStringLiteral("another window") : existing->label},
                    {QStringLiteral("remote"), existing->remote},
                    {QStringLiteral("attachedAtMs"), existing->attachedAtMs},
                };
            }
            client->sendJson(FrameType::WindowAttachAck, rej);
            return;
        }
    }

    QString assignedToken;
    QString assignedId;
    if (replacedSameWindow) {
        assignedToken = presentedToken;
        assignedId = existingWindowId;
    } else {
        assignedToken = (!displacedPrevious && !presentedToken.isEmpty())
                            ? presentedToken
                            : QUuid::createUuid().toString(QUuid::WithoutBraces);
        assignedId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        WindowAttachment att;
        att.client = client;
        att.windowToken = assignedToken;
        att.windowId = assignedId;
        att.label = label;
        att.remote = isRemote;
        att.attachedAtMs = nowMs;
        att.lastActiveMs = nowMs;
        att.acked = false;
        m_windows.append(att);
        if (m_lastActiveWindowToken.isEmpty() || m_lastActiveWindowToken == assignedToken) {
            m_lastActiveWindowToken = assignedToken;
        }
    }
    client->setWindowClient(true);
    client->setWindowToken(assignedToken);
    if (WindowAttachment* w = findWindowByToken(assignedToken)) {
        w->headlessChecks = obj.value(QStringLiteral("headlessChecks")).toBool(false);
        w->queueChecks = obj.value(QStringLiteral("queueChecks")).toBool(false);
        w->proofRuns = obj.value(QStringLiteral("proofRuns")).toBool(false);
    }

    // Seed sessionAutoApprove only when no other window was already attached (or
    // on takeover), so a joining window never overwrites daemon state passively.
    if ((!hadOtherWindows || displacedPrevious) && obj.contains(QStringLiteral("sessionAutoApprove")) && m_approvalDesk) {
        m_approvalDesk->setSessionAutoApprove(obj.value(QStringLiteral("sessionAutoApprove")).toBool());
    }
    // Step 4b Decision 4: on a remote-managed daemon, passive WindowAttach only
    // seeds approval mode when the daemon has no mode set yet. Last explicit
    // WindowUpdate wins; joining windows receive the daemon's current mode in
    // WindowAttachAck.snapshot.
    if (m_remoteManaged && (obj.contains(QStringLiteral("approvalMode")) ||
                            obj.contains(QStringLiteral("sandboxApprovalMode")))) {
        const QString seedMode = m_remoteApprovalMode.isEmpty() ? obj.value(QStringLiteral("approvalMode")).toString() : QString();
        const QString seedSandbox =
            m_remoteSandboxApprovalMode.isEmpty() ? obj.value(QStringLiteral("sandboxApprovalMode")).toString() : QString();
        if (!seedMode.isEmpty() || !seedSandbox.isEmpty()) {
            applyRemoteApprovalMode(seedMode, seedSandbox);
        }
    }
    if (!isRemote && obj.value(QStringLiteral("windowEnv")).isArray()) {
        QStringList env;
        for (const QJsonValue& v : obj.value(QStringLiteral("windowEnv")).toArray()) env << v.toString();
        if (!env.isEmpty()) m_windowEnv = env;
    }
    // 2a -> 2b upgrade migration: if the attaching local window carries in-flight
    // tasks/parentOf from in-process mode and the daemon has none yet, adopt them.
    if (!isRemote &&
        (obj.value(QStringLiteral("initialTasks")).isArray() || obj.value(QStringLiteral("initialParentOf")).isObject())) {
        QJsonObject initState;
        if (obj.value(QStringLiteral("initialTasks")).isArray())
            initState[QStringLiteral("tasks")] = obj.value(QStringLiteral("initialTasks")).toArray();
        if (obj.value(QStringLiteral("initialParentOf")).isObject())
            initState[QStringLiteral("parentOf")] = obj.value(QStringLiteral("initialParentOf")).toObject();
        applyHandoffState(initState, true);
    }
    reloadOpenTasksFromSessions();
    // Queue work that waits on a window (a gone worker's resume, a review, a
    // gone reviewer's replacement) goes on once this one's settled in.
    QTimer::singleShot(1000, this, [this] { queueWindowAttached(); });
    queueLookForQueues();
    // Now, so the snapshot has what every other window was told.
    queuePushLed();

    QJsonObject ack{
        {QStringLiteral("ok"), true},
        {QStringLiteral("ownsControlSocket"), m_controlServer != nullptr},
        {QStringLiteral("controlSocketPath"), m_controlSocketPath},
        {QStringLiteral("windowToken"), assignedToken},
        {QStringLiteral("windowId"), assignedId},
        {QStringLiteral("snapshot"), buildStateSnapshot()},
    };
    if (displacedPrevious) {
        ack[QStringLiteral("displacedPrevious")] = true;
        ack[QStringLiteral("previousWindow")] = previousWindow;
    }
    QJsonArray caps;
    if (!m_disableFsCapabilities) {
        const bool hasGit = !QStandardPaths::findExecutable(QStringLiteral("git")).isEmpty();
        const bool hasRg = !QStandardPaths::findExecutable(QStringLiteral("rg")).isEmpty();
        caps.append(QStringLiteral("fs"));
        caps.append(QStringLiteral("search"));
        caps.append(QStringLiteral("watch"));
        if (hasGit) caps.append(QStringLiteral("git"));
        ack[QStringLiteral("tools")] = QJsonObject{
            {QStringLiteral("git"), hasGit},
            {QStringLiteral("rg"), hasRg},
        };
    }
    if (!m_disableTakeover) {
        caps.append(QStringLiteral("takeover"));
        caps.append(QStringLiteral("multi_window"));
    }
    caps.append(QStringLiteral("headless_checks"));
    caps.append(QStringLiteral("queue_checks"));
    caps.append(QStringLiteral("risk_alarm"));
    caps.append(QStringLiteral("kept_proofs"));
    if (!caps.isEmpty()) {
        ack[QStringLiteral("capabilities")] = caps;
    }
    client->sendJson(FrameType::WindowAttachAck, ack);
    if (WindowAttachment* w = findWindowByClient(client)) w->acked = true;
    // A lone window learns the list from its snapshot; only tell the others.
    if (m_windows.size() > 1) pushWindowList();
}

namespace {
// Bounds on what a window may store per tab: a tab holds at most 16 panes
// (PaneLayout::kMaxPanes), and the layout is a small tree.
constexpr int kMaxTabLayoutPanes = 16;
constexpr int kMaxTabLayoutBytes = 32 * 1024;
constexpr int kMaxTabLayouts = 256;
}  // namespace

void DaemonServer::setTabLayout(const QString& tabId, const QJsonObject& layout, qint64 atMs) {
    if (tabId.isEmpty() || tabId.size() > 128) return;
    QJsonObject sessions;
    const QJsonObject listed = layout.value(QStringLiteral("sessions")).toObject();
    for (auto it = listed.constBegin(); it != listed.constEnd(); ++it) {
        const QString sid = it.value().toString();
        if (!it.key().isEmpty() && !sid.isEmpty() && m_sessions.contains(sid)) sessions[it.key()] = sid;
    }
    if (sessions.isEmpty() || sessions.size() > kMaxTabLayoutPanes || !layout.value(QStringLiteral("tree")).isObject()) {
        m_tabLayouts.remove(tabId);
        return;
    }
    QJsonObject stored{
        {QStringLiteral("tabId"), tabId},
        {QStringLiteral("tree"), layout.value(QStringLiteral("tree")).toObject()},
        {QStringLiteral("sessions"), sessions},
        {QStringLiteral("updatedAtMs"), atMs > 0 ? atMs : QDateTime::currentMSecsSinceEpoch()},
    };
    const QString active = layout.value(QStringLiteral("activePane")).toString();
    if (!active.isEmpty()) stored[QStringLiteral("activePane")] = active;
    const QString title = layout.value(QStringLiteral("title")).toString();
    if (!title.isEmpty()) stored[QStringLiteral("title")] = title;
    if (QJsonDocument(stored).toJson(QJsonDocument::Compact).size() > kMaxTabLayoutBytes) return;

    // A session belongs to the tab that listed it last (a pane moved to
    // another tab or window leaves the old layout).
    QSet<QString> mine;
    for (const QJsonValue& v : sessions) mine.insert(v.toString());
    for (auto it = m_tabLayouts.begin(); it != m_tabLayouts.end();) {
        if (it.key() == tabId) {
            ++it;
            continue;
        }
        QJsonObject other = it.value().value(QStringLiteral("sessions")).toObject();
        bool changed = false;
        for (auto o = other.begin(); o != other.end();) {
            if (mine.contains(o.value().toString())) {
                o = other.erase(o);
                changed = true;
            } else {
                ++o;
            }
        }
        if (other.isEmpty()) {
            it = m_tabLayouts.erase(it);
            continue;
        }
        if (changed) it.value()[QStringLiteral("sessions")] = other;
        ++it;
    }
    m_tabLayouts.insert(tabId, stored);
    while (m_tabLayouts.size() > kMaxTabLayouts) {
        auto oldest = m_tabLayouts.begin();
        for (auto it = m_tabLayouts.begin(); it != m_tabLayouts.end(); ++it) {
            if (it.value().value(QStringLiteral("updatedAtMs")).toInteger() <
                oldest.value().value(QStringLiteral("updatedAtMs")).toInteger())
                oldest = it;
        }
        m_tabLayouts.erase(oldest);
    }
}

void DaemonServer::forgetSessionInTabLayouts(const QString& sessionId) {
    for (auto it = m_tabLayouts.begin(); it != m_tabLayouts.end();) {
        QJsonObject sessions = it.value().value(QStringLiteral("sessions")).toObject();
        bool changed = false;
        for (auto s = sessions.begin(); s != sessions.end();) {
            if (s.value().toString() == sessionId) {
                s = sessions.erase(s);
                changed = true;
            } else {
                ++s;
            }
        }
        if (sessions.isEmpty()) {
            it = m_tabLayouts.erase(it);
            continue;
        }
        if (changed) it.value()[QStringLiteral("sessions")] = sessions;
        ++it;
    }
}

QJsonArray DaemonServer::tabLayoutsJson() const {
    QList<QJsonObject> list = m_tabLayouts.values();
    std::stable_sort(list.begin(), list.end(), [](const QJsonObject& a, const QJsonObject& b) {
        const qint64 ta = a.value(QStringLiteral("updatedAtMs")).toInteger();
        const qint64 tb = b.value(QStringLiteral("updatedAtMs")).toInteger();
        if (ta != tb) return ta < tb;
        return a.value(QStringLiteral("tabId")).toString() < b.value(QStringLiteral("tabId")).toString();
    });
    QJsonArray out;
    for (const QJsonObject& o : list) out.append(o);
    return out;
}

void DaemonServer::handleWindowUpdate(DaemonClient* client, const QByteArray& payload) {
    WindowAttachment* win = findWindowByClient(client);
    if (!win) return;
    const QJsonObject obj = QJsonDocument::fromJson(payload).object();
    const QString kind = obj.value(QStringLiteral("kind")).toString();

    if (kind == QLatin1String("pane_meta")) {
        const QString sid = obj.value(QStringLiteral("sessionId")).toString();
        const QString pid = obj.value(QStringLiteral("paneId")).toString();
        DaemonSession* s = !sid.isEmpty() ? m_sessions.value(sid, nullptr) : findSessionByPaneId(pid);
        if (!s) return;
        const QJsonObject meta = obj.value(QStringLiteral("meta")).toObject();
        for (auto it = meta.constBegin(); it != meta.constEnd(); ++it) {
            s->meta[it.key()] = it.value();
        }
        return;
    }

    if (kind == QLatin1String("focus")) {
        const QString paneId = obj.value(QStringLiteral("paneId")).toString();
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        win->focusedPaneId = paneId;
        win->lastActiveMs = nowMs;
        m_lastActiveWindowToken = win->windowToken;
        m_focusedPaneId = paneId;
        // The window itself came to the front, not just another pane in it.
        if (obj.value(QStringLiteral("activated")).toBool()) queuePrWatchAll();
        if (DaemonSession* s = findSessionByPaneId(paneId)) {
            if (PtyAttachment* att = s->findAttachmentByWindow(win->windowToken)) {
                att->lastActiveMs = nowMs;
                promoteSizeOwner(s, win->windowToken, att->client, /*forceApply=*/false);
            }
        }
        return;
    }

    if (kind == QLatin1String("tab_layout")) {
        setTabLayout(obj.value(QStringLiteral("tabId")).toString(), obj.value(QStringLiteral("layout")).toObject());
        return;
    }

    if (kind == QLatin1String("tab_titles")) {
        const QJsonObject titles = obj.value(QStringLiteral("titles")).toObject();
        for (auto it = titles.constBegin(); it != titles.constEnd(); ++it) {
            m_tabTitles.insert(it.key(), it.value().toString());
            for (DaemonSession* s : m_sessions) {
                if (s->tabId() == it.key()) s->meta[QStringLiteral("tabTitle")] = it.value().toString();
            }
        }
        return;
    }

    if (kind == QLatin1String("heuristic_state")) {
        const QString sid = obj.value(QStringLiteral("sessionId")).toString();
        const QString pid = obj.value(QStringLiteral("paneId")).toString();
        DaemonSession* s = !sid.isEmpty() ? m_sessions.value(sid, nullptr) : findSessionByPaneId(pid);
        if (!s || !s->agent || s->agent->hookAuthoritative()) return;
        AgentStateDetector::State st = AgentStateDetector::Idle;
        if (AgentStateDetector::stateFromName(obj.value(QStringLiteral("state")).toString(), st)) {
            const qint64 ms = qint64(obj.value(QStringLiteral("changedAtMs")).toInteger(0));
            const QDateTime at = ms > 0 ? QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::utc())
                                        : QDateTime::currentDateTimeUtc();
            s->agent->restoreState(st, at, false);
        }
        return;
    }

    if (kind == QLatin1String("command_finished")) {
        const QString sid = obj.value(QStringLiteral("sessionId")).toString();
        const QString pid = obj.value(QStringLiteral("paneId")).toString();
        DaemonSession* s = !sid.isEmpty() ? m_sessions.value(sid, nullptr) : findSessionByPaneId(pid);
        // The agent session it was in is over. Its status is left to the hooks
        // and heuristic_state: waits, checks and the queue follow that.
        if (s) {
            s->logPath.clear();
            s->commandOverAtMs = telemetry::askedAtMs({});
        }
        return;
    }

    // An event only a window can tell, for the `events` stream (protocol §4):
    // a shell command that finished, which it reads from the pane's output.
    if (kind == QLatin1String("ipc_event")) {
        const QJsonObject event = obj.value(QStringLiteral("event")).toObject();
        if (event.value(QStringLiteral("type")).toString() != QLatin1String("command")) return;
        const DaemonSession* s = findSessionByPaneId(event.value(QStringLiteral("pane_id")).toString());
        if (s && reportsCommands(s, win->windowToken)) broadcastIpcEvent(event);
        return;
    }

    if (kind == QLatin1String("approval_resolve")) {
        if (!m_approvalDesk) return;
        const int id = obj.value(QStringLiteral("id")).toInt();
        const bool accepted = obj.value(QStringLiteral("accepted")).toBool();
        const QString remember = obj.value(QStringLiteral("remember")).toString();
        m_currentApprovalResolverLabel = win->label;
        m_approvalDesk->resolve(id, accepted, remember);
        m_currentApprovalResolverLabel.clear();
        return;
    }

    if (kind == QLatin1String("session_auto_approve")) {
        if (m_approvalDesk) {
            m_currentApprovalResolverLabel = win->label;
            m_currentModeChanger = client;
            m_explicitModeChange = true;
            m_approvalDesk->setSessionAutoApprove(obj.value(QStringLiteral("enabled")).toBool());
            m_explicitModeChange = false;
            m_currentApprovalResolverLabel.clear();
            m_currentModeChanger = nullptr;
        }
        return;
    }

    if (kind == QLatin1String("approval_mode")) {
        if (m_remoteManaged) {
            m_explicitModeChange = true;
            applyRemoteApprovalMode(obj.value(QStringLiteral("mode")).toString(),
                                    obj.value(QStringLiteral("sandboxMode")).toString());
            m_explicitModeChange = false;
            pushApprovalModeEvent(win->label, /*force=*/true, client);
        }
        return;
    }

    // A pane's proof commands it runs for us (proof_run) wait for its checks, or start.
    if (kind == QLatin1String("proof_waiting")) {
        proofWaiting(obj.value(QStringLiteral("paneId")).toString(), qint64(obj.value(QStringLiteral("atMs")).toInteger(0)),
                     obj.value(QStringLiteral("waiting")).toBool());
        return;
    }

    // A window saved an answer about a fetched verify.toml.
    if (kind == QLatin1String("verify_answered")) {
        if (m_verify) m_verify->recheckAnswers();
        return;
    }

    if (handleRiskUpdate(client, kind, obj)) return;

    if (kind == QLatin1String("config_reload")) {
        applyConfig();
        return;
    }
}

void DaemonServer::handleForwardResponse(DaemonClient* client, const QByteArray& payload) {
    WindowAttachment* win = findWindowByClient(client);
    if (!win) return;
    const QJsonObject obj = QJsonDocument::fromJson(payload).object();
    const int reqId = obj.value(QStringLiteral("reqId")).toInt();
    if (!m_pendingForwards.contains(reqId)) return;
    if (m_pendingForwards.value(reqId).windowToken != win->windowToken) return;
    PendingForward pf = m_pendingForwards.take(reqId);
    const QJsonObject resp = obj.value(QStringLiteral("response")).toObject();
    const QJsonObject finalResp = resp.isEmpty() ? ipcFail(QStringLiteral("Invalid forwarded response")) : resp;
    if (pf.onResponse) {
        pf.onResponse(finalResp);
        return;
    }
    if (!pf.connection || pf.connection->closed()) return;
    pf.connection->reply(finalResp);
}

void DaemonServer::forwardToWindow(IpcConnection* conn, const QJsonObject& request, const QString& callerPane,
                                   std::function<void(const QJsonObject&)> onResponse, DaemonClient* targetWindow) {
    DaemonClient* target = (targetWindow && !targetWindow->isClosed()) ? targetWindow : activeWindowClient(false);
    if (!target || target->isClosed()) {
        const QJsonObject err = ipcFail(QStringLiteral("No window attached"), true);
        if (onResponse) onResponse(err);
        else if (conn && !conn->closed()) conn->reply(err);
        return;
    }
    const WindowAttachment* win = findWindowByClient(target);
    const QString winToken = win ? win->windowToken : target->windowToken();
    const int reqId = m_nextForwardReqId++;
    m_pendingForwards.insert(reqId, PendingForward{conn, winToken, std::move(onResponse)});
    QJsonObject msg{
        {QStringLiteral("reqId"), reqId},
        {QStringLiteral("restricted"), conn ? conn->restricted() : false},
        {QStringLiteral("peerPid"), qint64(conn ? conn->peerPid() : 0)},
        {QStringLiteral("request"), request},
    };
    if (!callerPane.isEmpty()) msg[QStringLiteral("callerPane")] = callerPane;
    target->sendJson(FrameType::ForwardRequest, msg);
}

void DaemonServer::failPendingForwards(const QString& error, bool noWindow, bool windowClosed) {
    const auto pending = m_pendingForwards;
    m_pendingForwards.clear();
    QJsonObject err = ipcFail(error, noWindow);
    if (windowClosed) err[QStringLiteral("window_closed")] = true;
    for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
        if (it.value().onResponse) it.value().onResponse(err);
        else if (it.value().connection && !it.value().connection->closed()) it.value().connection->reply(err);
    }
}

void DaemonServer::failPendingForwardsForWindow(const QString& windowToken, const QString& error, bool noWindow) {
    if (windowToken.isEmpty()) return;
    QList<PendingForward> toFail;
    for (auto it = m_pendingForwards.begin(); it != m_pendingForwards.end();) {
        if (it.value().windowToken == windowToken) {
            toFail.append(it.value());
            it = m_pendingForwards.erase(it);
        } else {
            ++it;
        }
    }
    if (toFail.isEmpty()) return;
    QJsonObject err = ipcFail(error, noWindow);
    err[QStringLiteral("window_closed")] = true;
    for (const PendingForward& pf : toFail) {
        if (pf.onResponse) pf.onResponse(err);
        else if (pf.connection && !pf.connection->closed()) pf.connection->reply(err);
    }
}

void DaemonServer::pushStateEvent(const QJsonObject& event) { pushStateEventExcept(event, nullptr); }

void DaemonServer::pushStateEventExcept(const QJsonObject& event, DaemonClient* except) {
    if (m_windows.isEmpty()) return;
    const QByteArray encoded = encodeJsonFrame(FrameType::StateEvent, event);
    const QList<WindowAttachment> windows = m_windows;
    for (const WindowAttachment& w : windows) {
        if (w.acked && w.client && w.client != except && !w.client->isClosed()) w.client->sendRaw(encoded);
    }
}

void DaemonServer::pushApprovalsChanged() {
    if (!hasAttachedWindow() || !m_approvalDesk) return;
    pushStateEvent({{QStringLiteral("kind"), QStringLiteral("approvals")},
                    {QStringLiteral("approvals"), pendingApprovalsJson(m_approvalDesk)},
                    {QStringLiteral("sessionAutoApprove"), m_approvalDesk->sessionAutoApprove()}});
}

QJsonObject DaemonServer::buildStateSnapshot() const {
    QJsonObject sessionsObj;
    for (const DaemonSession* s : orderedSessions()) {
        QJsonObject entry = s->agentStateJson();
        addRefusedHosts(s, entry);
        entry[QStringLiteral("sessionId")] = s->id;
        entry[QStringLiteral("paneId")] = s->paneId();
        if (s->mailHeld) entry[QStringLiteral("mailHeld")] = true;
        // Additive: a session started with no pane (task spawn --headless)
        // is listed in the window's Agents inbox from this.
        if (s->meta.value(QStringLiteral("headless")).toBool()) {
            entry[QStringLiteral("headless")] = true;
            entry[QStringLiteral("meta")] = s->meta;
            if (s->exited) {
                entry[QStringLiteral("exited")] = true;
                entry[QStringLiteral("exitCode")] = s->exitCode;
            }
        }
        // A queue worker's in a tab too.
        if (const auto c = m_checks.constFind(s->paneId()); c != m_checks.cend()) entry[QStringLiteral("checks")] = *c;
        if (m_risk && m_risk->knows(s->id)) entry[QStringLiteral("risk")] = m_risk->save(s->id);
        sessionsObj[s->id] = entry;
    }
    const QJsonObject taskSnap = serializeTasksSnapshot();
    QJsonObject snap{
        {QStringLiteral("sessions"), sessionsObj},
        {QStringLiteral("approvals"), pendingApprovalsJson(m_approvalDesk)},
        {QStringLiteral("sessionAutoApprove"), m_approvalDesk ? m_approvalDesk->sessionAutoApprove() : false},
        {QStringLiteral("approvalMode"), effectiveApprovalMode()},
        {QStringLiteral("sandboxApprovalMode"), effectiveSandboxApprovalMode()},
        {QStringLiteral("windows"), windowsListJson()},
        {QStringLiteral("tasks"), taskSnap.value(QStringLiteral("tasks"))},
        {QStringLiteral("parentOf"), taskSnap.value(QStringLiteral("parentOf"))},
    };
    // Proof from panes that aren't task workers (a worker's is in `tasks`).
    QJsonObject proofs;
    for (auto it = m_paneProofs.cbegin(); it != m_paneProofs.cend(); ++it) proofs[it.key()] = it.value();
    snap[QStringLiteral("proofs")] = proofs;
    // Finished proof of panes that have closed, until dismissed (keptproof.h).
    snap[QStringLiteral("keptProofs")] = keptproof::toJson(m_keptProofs);
    // Which panes lead what in the queues (queuePushLed).
    snap[QStringLiteral("queueLeads")] = m_queueLedTold;
    // What each agent is doing, and for what (agentWorkSoon).
    QJsonObject work;
    for (auto it = m_agentWorkTold.cbegin(); it != m_agentWorkTold.cend(); ++it) work[it.key()] = it.value();
    snap[QStringLiteral("agentWork")] = work;
    return snap;
}

QList<DaemonSession*> DaemonServer::orderedSessions() const {
    QList<DaemonSession*> out;
    out.reserve(m_sessions.size());
    for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) out << it.value();
    std::stable_sort(out.begin(), out.end(), [](const DaemonSession* a, const DaemonSession* b) {
        if (a->createdAtMs != b->createdAtMs) return a->createdAtMs < b->createdAtMs;
        return a->id < b->id;
    });
    return out;
}

DaemonSession* DaemonServer::findSessionByPaneId(const QString& paneId) const {
    if (paneId.isEmpty()) return nullptr;
    if (DaemonSession* direct = m_sessions.value(paneId, nullptr)) return direct;
    for (DaemonSession* s : m_sessions) {
        if (s->paneId() == paneId) return s;
    }
    return nullptr;
}

QString DaemonServer::callerPaneForConnection(IpcConnection* conn) const {
    if (!conn || conn->peerPid() <= 0) return {};
    QHash<qint64, QString> panePids;
    for (DaemonSession* s : m_sessions) {
        if (s->pty && s->pty->pid() > 0) panePids.insert(qint64(s->pty->pid()), s->paneId());
    }
    return agentmail::paneForPid(conn->peerPid(), panePids, agentmail::procParent);
}

bool DaemonServer::mayDrive(IpcConnection* conn, const DaemonSession* target, const DaemonSession* caller) const {
    if (!conn || !conn->restricted()) return true;
    if (!caller || !caller->isSandboxed() || !target) return false;
    if (caller == target) return true;
    return Sandbox::mayDrive({caller->isSandboxed(), caller->sandboxRoot(), caller->sandboxAllowNetwork(), caller->sandboxHosts()},
                             {target->isSandboxed(), target->sandboxRoot(), target->sandboxAllowNetwork(), target->sandboxHosts()});
}

bool DaemonServer::maySee(IpcConnection* conn, const DaemonSession* target, const DaemonSession* caller) const {
    if (mayDrive(conn, target, caller)) return true;
    if (!caller || !target) return false;
    if (m_parentOf.value(caller->paneId()) == target->paneId()) return true;
    if (const taskboard::Task* t = taskOfWorkerConst(caller->paneId())) return t->leadPane == target->paneId();
    return false;
}

QJsonObject DaemonServer::sessionPaneInfo(const DaemonSession* s) const {
    const QString pid = s->paneId();
    QJsonObject info{
        {QStringLiteral("pane_id"), pid},
        {QStringLiteral("short_id"), shortIdOf(pid)},
        {QStringLiteral("tab_id"), s->tabId()},
        {QStringLiteral("type"), QStringLiteral("terminal")},
        {QStringLiteral("cwd"), s->currentCwd()},
        {QStringLiteral("focused"), !m_focusedPaneId.isEmpty() && pid == m_focusedPaneId},
        {QStringLiteral("agent_status"), s->agent ? s->agent->stateName() : QStringLiteral("idle")},
        {QStringLiteral("process_id"), qint64(s->pty ? s->pty->pid() : 0)},
        {QStringLiteral("session_id"), s->id},
    };
    if (!s->name().isEmpty()) info[QStringLiteral("name")] = s->name();
    if (s->isSandboxed()) info[QStringLiteral("sandbox")] = true;
    if (s->exited) info[QStringLiteral("exited")] = true;
    const taskboard::Worker* w = nullptr;
    if (const taskboard::Task* t = taskOfWorkerConst(pid, &w); t && w) {
        info[QStringLiteral("worker")] = w->id;
        info[QStringLiteral("task")] = t->id;
        if (!w->role.isEmpty()) info[QStringLiteral("role")] = w->role;
        info[QStringLiteral("task_status")] = w->status;
    }
    // A lead of an open task (§13.3); the newest when it leads several.
    const taskboard::Task* led = nullptr;
    for (const taskboard::Task& t : m_tasks)
        if (!t.done && t.leadPane == pid && (!led || t.created > led->created)) led = &t;
    if (led) info[QStringLiteral("leads")] = led->id;
    return info;
}

QJsonObject DaemonServer::sessionAgentListItem(const DaemonSession* s, const QDateTime& now) const {
    const QString pid = s->paneId();
    const QString tid = s->tabId();
    QString tab = m_tabTitles.value(tid);
    if (tab.isEmpty()) tab = s->tabTitle();
    if (tab.isEmpty()) tab = QFileInfo(s->currentCwd()).fileName();
    const QDateTime changedAt = s->agent ? s->agent->changedAt() : QDateTime::fromMSecsSinceEpoch(s->createdAtMs, QTimeZone::utc());
    QJsonObject item{
        {QStringLiteral("pane_id"), pid},
        {QStringLiteral("tab_id"), tid},
        {QStringLiteral("tab"), tab},
        {QStringLiteral("state"), s->agent ? s->agent->stateName() : QStringLiteral("idle")},
        {QStringLiteral("since_s"), qMax<qint64>(0, changedAt.secsTo(now))},
    };
    if (!s->name().isEmpty()) item[QStringLiteral("name")] = s->name();
    if (const auto u = usageFrom(s->telemetry)) {
        if (u->model) item[QStringLiteral("agent")] = telemetry::shortModel(*u->model);
        if (const auto cost = telemetry::estimatedCostUSD(*u, m_rates)) item[QStringLiteral("cost_usd")] = *cost;
    }
    const QString wt = s->meta.value(QStringLiteral("worktreeBranch")).toString();
    if (!wt.isEmpty()) item[QStringLiteral("worktree")] = wt;
    return item;
}

// Each window showing a session sees its commands finish and says so; only one
// of them is passed on. That's the window that has shown it longest, not the
// size owner: a window that joined since may have seen the command only in its
// replay, and the size owner changes whenever another window is used.
bool DaemonServer::reportsCommands(const DaemonSession* session, const QString& windowToken) const {
    for (const PtyAttachment& a : session->attachments)
        if (findWindowByTokenConst(a.windowToken)) return a.windowToken == windowToken;
    return false;
}

void DaemonServer::broadcastIpcEvent(const QJsonObject& event) {
    const QString evType = event.value(QStringLiteral("type")).toString();
    const QString evPane = event.value(QStringLiteral("pane_id")).toString();
    // The pane it's about, which a sandboxed subscriber must be allowed to
    // see. An edit whose pane is unknown or gone isn't shown to one either.
    const bool isDiff = evType == QLatin1String("diff");
    const QString about = isDiff ? event.value(QStringLiteral("approval_pane_id")).toString() : evPane;
    const DaemonSession* target = findSessionByPaneId(about);
    for (int i = m_subscribers.size() - 1; i >= 0; --i) {
        const EventSubscriber& sub = m_subscribers[i];
        if (!sub.connection || sub.connection->closed()) {
            m_subscribers.removeAt(i);
            continue;
        }
        if (!sub.type.isEmpty() && sub.type != evType) continue;
        if (!sub.paneId.isEmpty() && sub.paneId != evPane) continue;
        if (sub.restricted && (isDiff || !about.isEmpty())) {
            const DaemonSession* caller = findSessionByPaneId(sub.callerPane);
            if (!caller || !target || !maySee(sub.connection, target, caller)) continue;
        }
        if (!sub.connection->streamLine(event)) m_subscribers.removeAt(i);
    }
}

int DaemonServer::liveEventSubscribersForTest() const {
    return int(std::count_if(m_subscribers.cbegin(), m_subscribers.cend(), [](const EventSubscriber& sub) {
        return sub.connection && !sub.connection->closed();
    }));
}

void DaemonServer::handleEventsSubscribe(IpcConnection* conn, const QJsonObject& request, const QString& callerPane) {
    // Followers that hung up are otherwise only swept when an event goes out,
    // so in a quiet spell re-subscribing clients (status --follow) would fill
    // every slot. Sweep them first, as Automation::subscribe does.
    m_subscribers.removeIf(
        [](const EventSubscriber& sub) { return !sub.connection || sub.connection->closed(); });
    if (m_subscribers.size() >= 64) {
        conn->reply(ipcFail(QStringLiteral("Too many event subscribers")));
        return;
    }
    const QString paneFilter = request.value(QStringLiteral("pane_id")).toString().toLower();
    const QString typeFilter = request.value(QStringLiteral("type")).toString();
    if (!paneFilter.isEmpty() && !isUuid(paneFilter)) {
        conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: events")));
        return;
    }
    if (!conn->beginStream()) return;

    const bool restricted = conn->restricted();
    const DaemonSession* caller = restricted ? findSessionByPaneId(callerPane) : nullptr;
    // hello and the backlog go out before any live event can interleave:
    // everything here runs on one thread.
    const QString now = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'"));
    if (!conn->streamLine({{QStringLiteral("type"), QStringLiteral("hello")}, {QStringLiteral("at"), now}})) return;
    if (request.value(QStringLiteral("backlog")).toBool(true)) {
        auto sessions = orderedSessions();
        std::sort(sessions.begin(), sessions.end(),
                  [](const DaemonSession* a, const DaemonSession* b) { return a->paneId() < b->paneId(); });
        for (const DaemonSession* s : sessions) {
            const QString pid = s->paneId();
            if (!paneFilter.isEmpty() && paneFilter != pid) continue;
            if (!typeFilter.isEmpty() && typeFilter != QLatin1String("agent_state")) continue;
            if (restricted && !maySee(conn, s, caller)) continue;
            if (m_lastAgentEvent.contains(pid)) {
                if (!conn->streamLine(m_lastAgentEvent.value(pid))) return;
            }
        }
    }
    m_subscribers.append(EventSubscriber{conn, paneFilter, typeFilter, restricted, callerPane});
}

void DaemonServer::handleWaitAgentStatus(IpcConnection* conn, DaemonSession* session, const QString& status, int timeoutMs) {
    if (!session || !session->agent) {
        conn->reply(ipcFail(QStringLiteral("Pane not found")));
        return;
    }
    if (session->agent->stateName() == status) {
        conn->reply(ipcOk({{QStringLiteral("matched"), true}}));
        return;
    }
    auto* timer = new QTimer(this);
    timer->setSingleShot(true);
    QPointer<IpcConnection> cptr(conn);
    const QString sid = session->id;
    connect(timer, &QTimer::timeout, this, [this, cptr, timer] {
        for (int i = m_statusWaiters.size() - 1; i >= 0; --i) {
            if (m_statusWaiters[i].timer == timer) m_statusWaiters.removeAt(i);
        }
        timer->deleteLater();
        if (cptr && !cptr->closed()) cptr->reply(ipcOk({{QStringLiteral("matched"), false}}));
    });
    m_statusWaiters.append(StatusWaiter{conn, sid, status, timer});
    timer->start(timeoutMs);
}

void DaemonServer::resolveStatusWaiters(const QString& sessionId, const QString& newState, bool closed) {
    for (int i = m_statusWaiters.size() - 1; i >= 0; --i) {
        const StatusWaiter& w = m_statusWaiters[i];
        if (w.sessionId != sessionId) continue;
        if (!closed && w.targetState != newState) continue;
        QPointer<IpcConnection> conn = w.connection;
        QPointer<QTimer> timer = w.timer;
        m_statusWaiters.removeAt(i);
        if (timer) {
            timer->stop();
            timer->deleteLater();
        }
        if (conn && !conn->closed()) {
            if (closed) conn->reply(ipcFail(QStringLiteral("Pane closed while waiting")));
            else conn->reply(ipcOk({{QStringLiteral("matched"), true}}));
        }
    }
}

void DaemonServer::handleControlRequest(IpcConnection* conn, const QByteArray& line) {
    const QByteArray trimmed = line.trimmed();
    if (trimmed.isEmpty()) {
        conn->reply(ipcFail(QStringLiteral("Empty or invalid request")));
        return;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        conn->reply(ipcFail(QStringLiteral("Invalid JSON command")));
        return;
    }
    const QJsonObject r = doc.object();
    const QString action = r.value(QStringLiteral("action")).toString();
    if (action.isEmpty()) {
        conn->reply(ipcFail(QStringLiteral("Invalid JSON command")));
        return;
    }

    auto invalid = [&] { conn->reply(ipcFail(QStringLiteral("Invalid arguments for command: %1").arg(action))); };
    auto refuse = [&] { conn->reply(ipcFail(QStringLiteral("Not allowed from a sandboxed pane: %1").arg(action))); };
    auto refuseReviewer = [&] {
        conn->reply(ipcFail(QString::fromLatin1(taskboard::kQueueReviewerRefusal).arg(action)));
    };

    // Confinement follows the caller, not the socket: a request from a
    // sandboxed pane is restricted on either socket (a takeover, or a mount
    // the person added, could hand it the real one), and so is everything
    // this connection does after (conn->restricted(), as forwarded to the
    // window too). One on the sandbox socket whose pane can't be found is
    // refused outright.
    const QString callerPaneId = callerPaneForConnection(conn);
    const DaemonSession* callerSession = !callerPaneId.isEmpty() ? findSessionByPaneId(callerPaneId) : nullptr;
    if (callerSession && callerSession->isSandboxed()) conn->setRestricted(true);
    const bool restricted = conn->restricted();
    if (restricted && !callerSession) {
        conn->reply(ipcFail(QStringLiteral("Not allowed from a sandboxed pane Cortland can't find: %1").arg(action)));
        return;
    }

    if (restricted) {
        if (action == QLatin1String("focus_attention") || action == QLatin1String("approval_list") ||
            action == QLatin1String("approval_resolve") || action == QLatin1String("worktree_remove") ||
            action == QLatin1String("worktree_prune")) {
            return refuse();
        }
    }

    // A web link for the person's browser. Decided here from the caller's own
    // sandbox, and again in the window, which opens it.
    if (action == QLatin1String("open_url")) {
        if (!r.value(QStringLiteral("url")).isString()) return invalid();
        std::optional<Sandbox::Confinement> confined;
        if (callerSession && callerSession->isSandboxed())
            confined = Sandbox::Confinement{true, callerSession->sandboxRoot(), callerSession->sandboxAllowNetwork(),
                                            callerSession->sandboxHosts()};
        const weblink::Decision link = weblink::decide(r.value(QStringLiteral("url")).toString(), restricted, confined);
        if (!link.error.isEmpty()) {
            conn->reply(ipcFail(link.error));
            return;
        }
        // The window that shows the pane knows its sandbox. For a headless
        // session or a shell outside Cortland, one on this machine: a remote
        // window refuses.
        DaemonClient* window = windowForSession(callerSession, false);
        if (!window) window = localWindowClient();
        if (!window) window = activeWindowClient(false);
        if (!window) {
            conn->reply(ipcFail(weblink::noWindow(), true));
            return;
        }
        return forwardToWindow(conn, r, callerPaneId, {}, window);
    }

    QJsonObject req = r;
    QString paneId = req.value(QStringLiteral("pane_id")).toString();
    static const QSet<QString> kNamedTargetActions = {
        QStringLiteral("pane_current"),     QStringLiteral("pane_close"),       QStringLiteral("pane_send_text"),
        QStringLiteral("pane_run"),         QStringLiteral("pane_send_key"),    QStringLiteral("pane_rename"),
        QStringLiteral("events"),           QStringLiteral("wait_agent_status"), QStringLiteral("pane_sandbox_info"),
        QStringLiteral("approval_list"),    QStringLiteral("agent_summary"),    QStringLiteral("pane_split"),
        QStringLiteral("pane_focus"),       QStringLiteral("pane_read"),        QStringLiteral("wait_output"),
        QStringLiteral("pane_message"),     QStringLiteral("wait_children"),    QStringLiteral("task_accept"),
        QStringLiteral("task_close"),       QStringLiteral("verify_run"),       QStringLiteral("task_send_back"),
    };
    if (kNamedTargetActions.contains(action) && req.value(QStringLiteral("pane_id")).isString() && !paneId.isEmpty()) {
        if (isUuid(paneId)) {
            paneId = paneId.toLower();
            req[QStringLiteral("pane_id")] = paneId;
        } else {
            QString resolveErr;
            const QString resolved = panenames::resolve(paneId, paneDirectory(conn, callerSession), &resolveErr);
            if (resolved.isEmpty() &&
                (action == QLatin1String("task_accept") || action == QLatin1String("task_close"))) {
                // A worker id of a done task already evicted from memory.
                if (const EvictedTask* e = taskboard::isWorkerId(paneId.trimmed().toLower()) ? evictedTask(paneId) : nullptr;
                    e && (!restricted || e->leadPane == callerPaneId)) {
                    replyEvictedTask(conn, action, *e);
                    return;
                }
            }
            if (resolved.isEmpty() && action == QLatin1String("pane_read"))
                return readExitedPane(conn, req, paneId, callerPaneId, callerSession, resolveErr);
            if (resolved.isEmpty()) {
                conn->reply(ipcFail(resolveErr));
                return;
            }
            paneId = resolved;
            req[QStringLiteral("pane_id")] = paneId;
        }
    } else if (isUuid(paneId)) {
        paneId = paneId.toLower();
        req[QStringLiteral("pane_id")] = paneId;
    }

    if (restricted && action == QLatin1String("show_diff")) {
        const DaemonSession* target = isUuid(paneId) ? findSessionByPaneId(paneId) : nullptr;
        if (!callerSession || !target || !mayDrive(conn, target, callerSession)) return refuse();
        // Besides its workspace, only the pane's own proof folder.
        for (const QString& path : approval::readings(req.value(QStringLiteral("path")).toString())) {
            const bool ownProof = target == callerSession && approval::inProofDir(path, callerSession->proofDir());
            if (!ownProof && !approval::isWithin(path, callerSession->sandboxRoot())) return refuse();
        }
    }

    // --- Direct daemon-handled actions (work with or without a window) ---

    if (action == QLatin1String("ping")) {
        // Its build id: cortland-ctl tells an older Cortland that needs a
        // restart from an unknown command by it.
        conn->reply(ipcOk({{QStringLiteral("build_id"), m_buildId}}));
        return;
    }

    if (action == QLatin1String("events")) {
        handleEventsSubscribe(conn, req, callerPaneId);
        return;
    }

    if (action == QLatin1String("agent_status")) {
        AgentStateDetector::State s;
        const QString statusTok = r.value(QStringLiteral("status")).toString();
        if (!isUuid(paneId) || !AgentStateDetector::stateForToken(statusTok, s)) return invalid();
        DaemonSession* sess = findSessionByPaneId(paneId);
        if (!sess) {
            if (DaemonClient* localWin = localWindowClient()) {
                return forwardToWindow(conn, r, callerPaneId, {}, localWin);
            }
            conn->reply(ipcFail(QStringLiteral("Terminal pane not found")));
            return;
        }
        if (restricted && !mayDrive(conn, sess, callerSession)) return refuse();
        const int protoVer = r.value(QStringLiteral("protocol_version")).toInt(0);
        if (protoVer < 2) sess->staleHelper = true;
        // The status came through its terminal already.
        if (!r.value(QStringLiteral("activity_only")).toBool()) sess->agentToken(statusTok);
        if (r.value(QStringLiteral("activity")).isObject()) {
            const QJsonObject activity = r.value(QStringLiteral("activity")).toObject();
            sess->agentActivity(activity);
            noteActivity(sess, sess->activity.take(activity, QDateTime::currentMSecsSinceEpoch()));
            mailTurnBegan(sess, activity);
        }
        conn->reply(ipcOk());
        return;
    }

    if (action == QLatin1String("pane_list")) {
        QJsonArray list;
        for (const DaemonSession* s : orderedSessions()) {
            if (s->exited) continue;
            if (restricted && !maySee(conn, s, callerSession)) continue;
            list.append(sessionPaneInfo(s));
        }
        conn->reply(ipcOk({{QStringLiteral("panes"), list}}));
        return;
    }

    if (action == QLatin1String("agent_list")) {
        QJsonArray list;
        const QDateTime now = QDateTime::currentDateTimeUtc();
        for (const DaemonSession* s : orderedSessions()) {
            if (s->exited) continue;
            if (!s->agent || s->agent->state() == AgentStateDetector::Idle) continue;
            if (restricted && !maySee(conn, s, callerSession)) continue;
            list.append(sessionAgentListItem(s, now));
        }
        conn->reply(ipcOk({{QStringLiteral("agents"), list}}));
        return;
    }

    if (action == QLatin1String("agent_summary")) {
        QJsonArray list;
        const QDateTime now = QDateTime::currentDateTimeUtc();
        if (r.contains(QStringLiteral("pane_id"))) {
            if (!isUuid(paneId)) return invalid();
            DaemonSession* s = findSessionByPaneId(paneId);
            if (!s || s->exited) {
                conn->reply(ipcFail(QStringLiteral("Pane not found")));
                return;
            }
            if (restricted && !maySee(conn, s, callerSession)) return refuse();
            QJsonObject item = sessionAgentListItem(s, now);
            const QString cwd = s->currentCwd();
            if (!cwd.isEmpty()) item[QStringLiteral("cwd")] = cwd;
            list.append(item);
        } else {
            for (const DaemonSession* s : orderedSessions()) {
                if (s->exited) continue;
                if (!s->agent || s->agent->state() == AgentStateDetector::Idle) continue;
                if (restricted && !maySee(conn, s, callerSession)) continue;
                QJsonObject item = sessionAgentListItem(s, now);
                const QString cwd = s->currentCwd();
                if (!cwd.isEmpty()) item[QStringLiteral("cwd")] = cwd;
                list.append(item);
            }
        }
        conn->reply(ipcOk({{QStringLiteral("agents"), list}}));
        return;
    }

    if (action == QLatin1String("status_summary")) {
        int working = 0, ready = 0, done = 0;
        QJsonArray agents;
        const QDateTime now = QDateTime::currentDateTimeUtc();
        for (const DaemonSession* s : orderedSessions()) {
            if (s->exited || !s->agent) continue;
            const QString state = s->agent->stateName();
            if (state == QLatin1String("idle")) continue;
            if (restricted && !maySee(conn, s, callerSession)) continue;
            if (state == QLatin1String("working")) ++working;
            else if (state == QLatin1String("ready")) ++ready;
            else if (state == QLatin1String("done")) ++done;
            agents.append(sessionAgentListItem(s, now));
        }
        const int approvals = m_approvalDesk ? m_approvalDesk->count() : 0;
        conn->reply(ipcOk({{QStringLiteral("working"), working},
                           {QStringLiteral("ready"), ready},
                           {QStringLiteral("done"), done},
                           {QStringLiteral("failed"), 0},
                           {QStringLiteral("approvals"), approvals},
                           {QStringLiteral("attention"), ready + approvals},
                           {QStringLiteral("agents"), agents}}));
        return;
    }

    if (action == QLatin1String("pane_current")) {
        if (r.contains(QStringLiteral("pane_id")) && !isUuid(paneId)) return invalid();
        const DaemonSession* s = r.contains(QStringLiteral("pane_id"))
                                     ? findSessionByPaneId(paneId)
                                     : (restricted ? callerSession : findSessionByPaneId(m_focusedPaneId));
        if (!s || s->exited) {
            conn->reply(ipcFail(QStringLiteral("Pane not found")));
            return;
        }
        if (restricted && !maySee(conn, s, callerSession)) return refuse();
        conn->reply(ipcOk({{QStringLiteral("pane"), sessionPaneInfo(s)}}));
        return;
    }

    if (action == QLatin1String("pane_rename")) {
        if (!isUuid(paneId) || !r.value(QStringLiteral("name")).isString()) return invalid();
        DaemonSession* s = findSessionByPaneId(paneId);
        if (!s || s->exited) {
            conn->reply(ipcFail(QStringLiteral("Pane not found")));
            return;
        }
        if (restricted && !mayDrive(conn, s, callerSession)) return refuse();
        QString newName;
        if (const QString error = renameError(s, r.value(QStringLiteral("name")).toString(), &newName); !error.isEmpty()) {
            conn->reply(ipcFail(error));
            return;
        }
        releaseName(newName, {}, s->paneId());
        s->meta[QStringLiteral("name")] = newName;
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("pane_renamed")},
                        {QStringLiteral("sessionId"), s->id},
                        {QStringLiteral("paneId"), s->paneId()},
                        {QStringLiteral("name"), newName}});
        conn->reply(ipcOk({{QStringLiteral("pane"), sessionPaneInfo(s)}}));
        return;
    }

    if (action == QLatin1String("pane_send_text") || action == QLatin1String("pane_run")) {
        if (!isUuid(paneId) || !r.value(QStringLiteral("text")).isString()) return invalid();
        QString text = r.value(QStringLiteral("text")).toString();
        if (text.size() > 1000000) return invalid();
        DaemonSession* s = findSessionByPaneId(paneId);
        if (!s || s->exited || !s->pty) {
            conn->reply(ipcFail(QStringLiteral("Terminal pane not found")));
            return;
        }
        if (restricted && !mayDrive(conn, s, callerSession)) return refuse();
        if (agentDrivesQueueReviewer(callerSession, s)) return refuseReviewer();
        // An agent can't be sent an envelope of the sender's own making; any
        // other program gets the text as it is.
        if (s->holdsAgent()) text = agentmail::defuseTags(text);
        // pane_run types the text as a paste, as the window's does: Codex
        // takes fast unbracketed keystrokes for a paste and turns the Enter
        // after them into a newline instead of sending.
        const QByteArray bytes = action == QLatin1String("pane_run")
                                     ? headlessvt::encodePaste(text, s->pasteMode.enabled())
                                     : text.toUtf8();
        // Text typed into its box: agent mail never joins it (agentmail.h).
        feedInputBox(s, bytes);
        if (s->agent && !bytes.isEmpty()) s->agent->handleInput(bytes);
        if (!bytes.isEmpty()) s->pty->write(bytes);
        if (action == QLatin1String("pane_send_text")) {
            conn->reply(ipcOk());
            return;
        }
        QPointer<IpcConnection> cptr(conn);
        const QString sid = s->id;
        QTimer::singleShot(150, this, [this, cptr, sid] {
            if (DaemonSession* target = m_sessions.value(sid, nullptr); target && !target->exited && target->pty) {
                feedInputBox(target, QByteArrayLiteral("\r"));
                if (target->agent) target->agent->handleInput(QByteArrayLiteral("\r"));
                target->pty->write(QByteArrayLiteral("\r"));
            }
            if (cptr && !cptr->closed()) cptr->reply(ipcOk());
        });
        return;
    }

    if (action == QLatin1String("pane_send_key")) {
        if (!isUuid(paneId) || !r.value(QStringLiteral("key")).isString()) return invalid();
        const QString key = r.value(QStringLiteral("key")).toString();
        if (key.isEmpty()) return invalid();
        DaemonSession* s = findSessionByPaneId(paneId);
        if (!s || s->exited || !s->pty) {
            conn->reply(ipcFail(QStringLiteral("Terminal pane not found")));
            return;
        }
        if (restricted && !mayDrive(conn, s, callerSession)) return refuse();
        if (agentDrivesQueueReviewer(callerSession, s)) return refuseReviewer();
        const QByteArray bytes = keyBytes(key);
        if (bytes.isEmpty()) {
            conn->reply(ipcFail(QStringLiteral("Unsupported key: %1").arg(key)));
            return;
        }
        const bool hadDraft = s->inputBox.draft();
        feedInputBox(s, bytes);
        if (s->agent) s->agent->handleInput(bytes);
        s->pty->write(bytes);
        if (hadDraft && !s->inputBox.draft()) scheduleFlush(paneId, 0);  // its box cleared: held mail can go
        conn->reply(ipcOk());
        return;
    }

    if (action == QLatin1String("pane_proof_dir")) {
        // The caller's own, by its process: a pane_id in the request counts for nothing.
        const QString dir = callerSession && !callerSession->exited ? callerSession->proofDir() : QString();
        conn->reply(dir.isEmpty() ? ipcFail(QStringLiteral("This process's pane has no proof folder"))
                                  : ipcOk({{QStringLiteral("path"), dir}}));
        return;
    }

    if (action == QLatin1String("pane_sandbox_info")) {
        if (r.contains(QStringLiteral("pane_id")) && !isUuid(paneId)) return invalid();
        const DaemonSession* s = r.contains(QStringLiteral("pane_id"))
                                     ? findSessionByPaneId(paneId)
                                     : (restricted ? callerSession : findSessionByPaneId(m_focusedPaneId));
        if (!s || s->exited) {
            conn->reply(ipcFail(QStringLiteral("Terminal pane not found")));
            return;
        }
        if (restricted && !maySee(conn, s, callerSession)) return refuse();
        QJsonObject info{{QStringLiteral("pane_id"), s->paneId()}, {QStringLiteral("sandboxed"), s->isSandboxed()}};
        if (s->isSandboxed()) {
            const auto hosts = s->sandboxHosts();
            info[QStringLiteral("network")] = s->sandboxAllowNetwork();
            info[QStringLiteral("network_mode")] = Sandbox::networkMode(s->sandboxAllowNetwork(), hosts.has_value());
            if (hosts) info[QStringLiteral("allow_hosts")] = QJsonArray::fromStringList(*hosts);
            addRefusedHosts(s, info);
            if (!s->sandboxRoot().isEmpty()) info[QStringLiteral("root")] = s->sandboxRoot();
            info[QStringLiteral("mounts")] = QJsonArray{};
        }
        conn->reply(ipcOk(info));
        return;
    }

    if (action == QLatin1String("wait_agent_status")) {
        const QString status = r.value(QStringLiteral("status")).toString();
        int t = 30000;
        if (r.contains(QStringLiteral("timeout_ms"))) {
            if (!r.value(QStringLiteral("timeout_ms")).isDouble()) return invalid();
            t = r.value(QStringLiteral("timeout_ms")).toInt(-1);
        }
        if (!isUuid(paneId) || !QStringList{QStringLiteral("idle"), QStringLiteral("working"), QStringLiteral("ready"), QStringLiteral("done")}.contains(status) || t < 1 || t > 3600000) {
            return invalid();
        }
        DaemonSession* s = findSessionByPaneId(paneId);
        if (!s || s->exited) {
            conn->reply(ipcFail(QStringLiteral("Pane not found")));
            return;
        }
        if (restricted && !maySee(conn, s, callerSession)) return refuse();
        handleWaitAgentStatus(conn, s, status, t);
        return;
    }

    if (action == QLatin1String("report_telemetry") || action == QLatin1String("reset_telemetry")) {
        if (!isUuid(paneId)) return invalid();
        DaemonSession* s = findSessionByPaneId(paneId);
        if (restricted && (!s || !mayDrive(conn, s, callerSession))) return refuse();
        QVariantMap usage;
        if (action == QLatin1String("report_telemetry")) {
            const auto parsed = telemetry::TranscriptUsage::fromJsonString(r.value(QStringLiteral("telemetry")).toString().toUtf8());
            if (!parsed) return invalid();
            usage = parsed->toJson().toVariantMap();
        }
        // Sent late (Grok's are), it says nothing once the pane has a newer
        // one, from a later turn or another session.
        const qint64 askedAt = telemetry::askedAtMs(r);
        if (s && askedAt < s->telemetryAtMs) {
            conn->reply(ipcOk());
            return;
        }
        QString logPath = r.value(QStringLiteral("log_path")).toString();
        if (s) {
            s->telemetryAtMs = askedAt;
            s->telemetry = usage;
            // The agent has exited since: it's in no session any more.
            if (askedAt < s->commandOverAtMs) logPath.clear();
        }
        // As it is in the sandbox; agy's and Grok's folders there are others here.
        if (s && s->isSandboxed() && logPath.size() <= 4096) {
            const codexsandbox::Workspace w{QDir::homePath(), s->sandboxRoot()};
            logPath = agysandbox::outsidePath(panelaunch::sandboxAgentsBase(), w, logPath);
            logPath = groksandbox::outsidePath(panelaunch::sandboxAgentsBase(), w, logPath);
        }
        if (s) {
            if (!logPath.isEmpty() && logPath.size() <= 4096) s->logPath = logPath;
            else if (action == QLatin1String("reset_telemetry")) s->logPath.clear();
            // Begun where no folder was mounted: its transcript is put where
            // everything here looks for it.
            if (s->isSandboxed() && !s->logPath.isEmpty() && !QFileInfo::exists(s->logPath))
                publishConversations(s, false);
            // A queue worker's or reviewer's conversation, once its transcript says (docs/queue.md, "Resume").
            if (!s->logPath.isEmpty() && isQueueLead(m_parentOf.value(paneId))) queueRecordConversation(paneId);
        }
        QJsonObject ev{{QStringLiteral("type"), QStringLiteral("telemetry")},
                       {QStringLiteral("pane_id"), paneId},
                       {QStringLiteral("at"), isoNow()},
                       {QStringLiteral("input_tokens"),
                        qint64(usage.value(QStringLiteral("inputTokens")).toLongLong() +
                               usage.value(QStringLiteral("cacheCreation5mTokens")).toLongLong() +
                               usage.value(QStringLiteral("cacheCreation1hTokens")).toLongLong() +
                               usage.value(QStringLiteral("cacheReadTokens")).toLongLong())},
                       {QStringLiteral("output_tokens"), qint64(usage.value(QStringLiteral("outputTokens")).toLongLong())},
                       {QStringLiteral("turns"), qint64(usage.value(QStringLiteral("userPrompts")).toLongLong())}};
        if (s && !s->tabId().isEmpty()) ev[QStringLiteral("tab_id")] = s->tabId();
        if (usage.contains(QStringLiteral("model"))) ev[QStringLiteral("model")] = usage.value(QStringLiteral("model")).toString();
        if (const auto u = usageFrom(usage)) {
            if (const auto cost = telemetry::estimatedCostUSD(*u, m_rates)) {
                ev[QStringLiteral("cost_usd")] = *cost;
                // A queue item's budget_usd (daemonqueue.cpp).
                if (isQueueLead(m_parentOf.value(paneId))) queueWorkerCost(paneId, *cost);
            }
        }
        broadcastIpcEvent(ev);
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("telemetry")},
                        {QStringLiteral("paneId"), paneId},
                        {QStringLiteral("telemetry"), QJsonObject::fromVariantMap(usage)},
                        {QStringLiteral("logPath"), logPath},
                        {QStringLiteral("agent"), r.value(QStringLiteral("agent")).toString()}});
        conn->reply(ipcOk());
        return;
    }

    if (action == QLatin1String("show_diff")) {
        const QString raw = r.value(QStringLiteral("path")).toString();
        if (!raw.startsWith(QLatin1Char('/')) || !r.value(QStringLiteral("old")).isString() ||
            !r.value(QStringLiteral("new")).isString()) {
            return invalid();
        }
        const QString path = approval::canonical(raw);
        if (QFileInfo(path).isDir()) return invalid();
        const QString oldText = r.value(QStringLiteral("old")).toString();
        const QString newText = r.value(QStringLiteral("new")).toString();
        if (oldText.isEmpty() && newText.isEmpty()) {
            return forwardToWindow(conn, r, callerPaneId);
        }
        const QString scope = isUuid(paneId) ? paneId : QString();
        if (!m_approvalDesk) {
            conn->reply(ipcFail(QStringLiteral("The approval desk is not available")));
            return;
        }
        QPointer<IpcConnection> cptr(conn);
        const int id = m_approvalDesk->request(scope, path, oldText, newText, [cptr](bool accepted) {
            if (cptr && !cptr->closed()) cptr->reply({{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), accepted}});
        }, approval::isAmbiguous(raw), callerPaneId);
        if (id > 0 && cptr) {
            connect(conn, &IpcConnection::hungUp, this, [this, id] {
                if (m_approvalDesk) m_approvalDesk->withdraw(id);
            });
            conn->watchForHangup();
        }
        return;
    }

    if (action == QLatin1String("approval_list")) {
        if (!m_approvalDesk) {
            conn->reply(ipcFail(QStringLiteral("The approval desk is not available")));
            return;
        }
        QJsonArray list;
        for (const QVariant& item : m_approvalDesk->pending()) {
            const QVariantMap m = item.toMap();
            const QString entryPane = m.value(QStringLiteral("paneId")).toString();
            if (!paneId.isEmpty() && entryPane != paneId) continue;
            QJsonArray lines;
            for (const QVariant& lv : m.value(QStringLiteral("lines")).toList()) {
                const QVariantMap l = lv.toMap();
                lines.append(QJsonObject{{QStringLiteral("kind"), l.value(QStringLiteral("kind")).toString()},
                                         {QStringLiteral("text"), l.value(QStringLiteral("text")).toString()},
                                         {QStringLiteral("old_line"), l.value(QStringLiteral("oldLine")).toInt()},
                                         {QStringLiteral("new_line"), l.value(QStringLiteral("newLine")).toInt()}});
            }
            const QDateTime requestedAt =
                QDateTime::fromMSecsSinceEpoch(m.value(QStringLiteral("requestedAt")).toLongLong(), QTimeZone::utc());
            QJsonObject card{{QStringLiteral("id"), m.value(QStringLiteral("id")).toInt()},
                             {QStringLiteral("path"), m.value(QStringLiteral("path")).toString()},
                             {QStringLiteral("name"), m.value(QStringLiteral("name")).toString()},
                             {QStringLiteral("directory"), m.value(QStringLiteral("directory")).toString()},
                             {QStringLiteral("is_new"), m.value(QStringLiteral("isNew")).toBool()},
                             {QStringLiteral("added"), m.value(QStringLiteral("added")).toInt()},
                             {QStringLiteral("removed"), m.value(QStringLiteral("removed")).toInt()},
                             {QStringLiteral("lines"), lines},
                             {QStringLiteral("always_ask"), m.value(QStringLiteral("alwaysAsk")).toBool()},
                             {QStringLiteral("reason"), m.value(QStringLiteral("reason")).toString()},
                             {QStringLiteral("requested_at"), isoNow(requestedAt)}};
            if (!entryPane.isEmpty()) card[QStringLiteral("pane_id")] = entryPane;
            if (const QString project = m.value(QStringLiteral("project")).toString(); !project.isEmpty())
                card[QStringLiteral("project")] = project;
            list.append(card);
        }
        conn->reply(ipcOk({{QStringLiteral("approvals"), list}}));
        return;
    }

    if (action == QLatin1String("approval_resolve")) {
        if (!r.contains(QStringLiteral("id")) || !r.value(QStringLiteral("id")).isDouble() ||
            !r.contains(QStringLiteral("accepted")) || !r.value(QStringLiteral("accepted")).isBool()) {
            return invalid();
        }
        const double rawId = r.value(QStringLiteral("id")).toDouble();
        if (rawId < double(std::numeric_limits<int>::min()) || rawId > double(std::numeric_limits<int>::max()))
            return invalid();
        const int id = int(rawId);
        const bool accepted = r.value(QStringLiteral("accepted")).toBool();
        const QString remember = r.value(QStringLiteral("remember")).toString();
        if (!approval::parseRemember(remember)) {
            conn->reply(ipcFail(
                QStringLiteral("Invalid remember value \"%1\": expected none, file, folder, or session").arg(remember)));
            return;
        }
        if (!m_approvalDesk) {
            conn->reply(ipcFail(QStringLiteral("The approval desk is not available")));
            return;
        }
        // An agent must not approve edits, its own or another agent's, nor turn
        // on auto-approve with --remember: only the person decides. From a pane
        // the detector says runs an agent, or the approval's own pane, refuse.
        // A plain shell pane, or a caller outside any pane, may still resolve.
        if (!callerPaneId.isEmpty()) {
            QString approvalPane;
            for (const QVariant& item : m_approvalDesk->pending()) {
                const QVariantMap m = item.toMap();
                if (m.value(QStringLiteral("id")).toInt() == id) approvalPane = m.value(QStringLiteral("paneId")).toString();
            }
            if (callerPaneId == approvalPane || (callerSession && callerSession->agent &&
                                                 callerSession->agent->state() != AgentStateDetector::Idle)) {
                conn->reply(ipcFail(QStringLiteral(
                    "Approvals are for the person to decide: they can't be resolved from an agent's pane")));
                return;
            }
        }
        if (!m_approvalDesk->resolve(id, accepted, remember)) {
            conn->reply(ipcFail(QStringLiteral("No pending approval %1").arg(id)));
            return;
        }
        conn->reply(ipcOk());
        return;
    }

    if (action == QLatin1String("pane_close")) {
        if (!isUuid(paneId)) return invalid();
        DaemonSession* s = findSessionByPaneId(paneId);
        if (DaemonClient* targetWin = s ? windowForSession(s, false) : nullptr) {
            return forwardToWindow(conn, req, callerPaneId, {}, targetWin);
        }
        if (!s && hasAttachedWindow()) {
            return forwardToWindow(conn, req, callerPaneId);
        }
        if (!s || s->exited) {
            conn->reply(ipcFail(QStringLiteral("Pane not found or cannot close the last pane")));
            return;
        }
        if (restricted && !mayDrive(conn, s, callerSession)) return refuse();
        destroySession(s->id, true);
        conn->reply(ipcOk());
        return;
    }

    if (action.startsWith(QLatin1String("task_"))) {
        handleTask(conn, action, req, paneId, callerPaneId, callerSession);
        return;
    }

    // The queue (docs/queue.md, daemonqueue.cpp).
    static const QSet<QString> kQueueActions = {
        QStringLiteral("queue_add"),   QStringLiteral("queue_list"),      QStringLiteral("queue_show"),
        QStringLiteral("queue_ready"), QStringLiteral("queue_accept"),    QStringLiteral("queue_send_back"),
        QStringLiteral("queue_retry"), QStringLiteral("queue_drop"),      QStringLiteral("queue_start"),
        QStringLiteral("queue_stop"),  QStringLiteral("queue_status"),    QStringLiteral("queue_order"),
        QStringLiteral("queue_template"), QStringLiteral("queue_allow"),    QStringLiteral("queue_verdict"),
        QStringLiteral("queue_answer"), QStringLiteral("queue_escalate"), QStringLiteral("queue_overrule"),
        QStringLiteral("queue_stack_dismiss"), QStringLiteral("queue_stack_diff"), QStringLiteral("queue_stack_pr"),
        QStringLiteral("queue_decide"), QStringLiteral("queue_propose"), QStringLiteral("queue_proposal_add"),
        QStringLiteral("queue_proposal_change"), QStringLiteral("queue_proposal_discard"),
        QStringLiteral("queue_ask_agent"), QStringLiteral("queue_draft"), QStringLiteral("queue_resume"),
        QStringLiteral("queue_set_lead"), QStringLiteral("queue_new_lead"), QStringLiteral("queue_lead_panes"), QStringLiteral("queue_recheck"),
        QStringLiteral("queue_update_base"), QStringLiteral("queue_unready"), QStringLiteral("queue_unsent_clear"),
        QStringLiteral("queue_merge_check"), QStringLiteral("queue_merge_output"), QStringLiteral("queue_audit"),
        QStringLiteral("queue_overview"),
        QStringLiteral("queue_item_diff"), QStringLiteral("queue_evidence_read"),
        QStringLiteral("queue_start_fix"), QStringLiteral("queue_rerun_ci"),
        QStringLiteral("queue_update_branch"),
    };
    if (kQueueActions.contains(action)) {
        handleQueue(conn, action, req, callerPaneId, callerSession);
        return;
    }

    if (action == QLatin1String("pane_message")) {
        handlePaneMessage(conn, req, paneId, callerPaneId, callerSession);
        return;
    }

    if (action == QLatin1String("wait_children")) {
        handleWaitChildren(conn, req, paneId, callerPaneId, callerSession);
        return;
    }

    if (action == QLatin1String("pane_split")) {
        handleSplitOrSpawn(conn, req, paneId, QString(), callerPaneId, callerSession);
        return;
    }

    if (action == QLatin1String("worktree_list") || action == QLatin1String("worktree_remove") ||
        action == QLatin1String("worktree_prune")) {
        handleWorktree(conn, action, req, callerPaneId, callerSession);
        return;
    }

    if (action == QLatin1String("pane_read")) {
        handlePaneRead(conn, req, paneId, callerPaneId, callerSession);
        return;
    }

    if (action == QLatin1String("wait_output")) {
        handleWaitOutput(conn, req, paneId, callerPaneId, callerSession);
        return;
    }

    if (action == QLatin1String("new_tab") && req.value(QStringLiteral("local_only")).toBool(false)) {
        DaemonClient* localWin = localWindowClient();
        if (!localWin) {
            conn->reply(ipcFail(QStringLiteral("No local window attached"), true));
            return;
        }
        forwardToWindow(conn, req, callerPaneId, {}, localWin);
        return;
    }

    if (action == QLatin1String("new_tab")) {
        forwardToWindow(conn, req, callerPaneId, {}, activeWindowClient(/*preferLocal=*/true));
        return;
    }

    // --- Window-owned actions (forwarded when attached, no_window otherwise) ---

    // The per-project checks run in the window that shows the pane (here for a
    // session with none, and a queue worker), for the caller's pane unless one is named.
    if (action == QLatin1String("verify_run")) {
        if (paneId.isEmpty()) paneId = callerPaneId;
        if (paneId.isEmpty()) {
            conn->reply(ipcFail(QStringLiteral("verify needs a pane: run it inside one, or name one with --pane")));
            return;
        }
        if (!isUuid(paneId)) return invalid();
        req[QStringLiteral("pane_id")] = paneId;
        DaemonSession* s = findSessionByPaneId(paneId);
        if (s && restricted && !mayDrive(conn, s, callerSession)) return refuse();
        if (!s) {
            // The window that has it says what it is.
            forwardToWindow(conn, req, callerPaneId, {}, activeWindowClient(false));
            return;
        }
        // Once its repository's heavy-check permit is free (gatedChecks):
        // joining checks already running in its worktree, as before.
        const bool wait = req.value(QStringLiteral("wait")).toBool();
        QPointer<IpcConnection> c(conn);
        QString label = senderLabel(paneId);
        // The queue item whose worker's pane this is, if any.
        std::optional<queue::Item> workersItem;
        GateCall call;
        call.pane = paneId;
        call.own = callerPaneId == paneId;
        call.waits = wait && call.own;
        {
            const taskboard::Worker* w = nullptr;
            const taskboard::Task* t = taskOfWorkerConst(paneId, &w);
            if (t && w && isQueueLead(t->leadPane)) {
                label = w->role;
                const QString queueRoot = queueRootOf(t->leadPane);
                if (!t->queueItem.isEmpty()) workersItem = queue::loadItem(queue::queueDir(queueRoot), t->queueItem);
                if (workersItem && workersItem->workerId != w->id) workersItem.reset();
                // The worker's own: its timeline says when they run, and with
                // --wait it waits for them, so its time in line isn't running time.
                if (workersItem && call.own) {
                    call.waiterRoot = queueRoot;
                    call.waiterItem = workersItem->id;
                    call.waiterTask = workersItem->task;
                    call.waiterId = w->id;
                }
            }
        }
        // Without --wait the run was asked for, whoever stays to hear about it.
        if (wait) call.alive = [c] { return c && !c->closed() && !c->peerGone(); };
        // Stopped by its worker (or killed): nobody asks again by itself, so
        // the windows hear that it isn't at its checks any more.
        if (call.waits) {
            conn->watchForHangup();
            connect(conn, &IpcConnection::hungUp, this, [this, root = call.waiterRoot, item = call.waiterItem, sid = s->id] {
                ownRunSay(root, item, sid);
            });
        }
        call.done = [c, wait](const QJsonObject& resp, qint64 waitedMs) {
            if (!wait || !c || c->closed()) return;
            QJsonObject out = resp;
            if (out.value(QStringLiteral("ok")).toBool()) {
                QJsonObject result = out.value(QStringLiteral("result")).toObject();
                result[QStringLiteral("checks_wait_ms")] = waitedMs;
                out[QStringLiteral("result")] = result;
            }
            c->reply(out);
        };
        auto full = [this, call, label, c, wait, paneId](const QString&) {
            gatedChecks(call, label, true, [this, c, wait, paneId](bool granted, const QString& reason) {
                if (wait || !c || c->closed()) return;
                if (!granted) {
                    // Answered now: they start when their turn comes.
                    c->reply({{QStringLiteral("ok"), true},
                              {QStringLiteral("result"), QJsonObject{{QStringLiteral("status"), QStringLiteral("waiting")},
                                                                     {QStringLiteral("reason"), reason}}}});
                    return;
                }
                // Started (or starting) now. Run here: answered as before, from
                // the run. In a window: the run the permit waits on is the one
                // asked of it, so it's said here that it runs (one request there).
                const DaemonSession* now = findSessionByPaneId(paneId);
                if (now && ownsChecks(now)) return runChecksFor(c, now, false);
                QJsonObject result{{QStringLiteral("status"), QStringLiteral("running")}};
                if (now && !now->repoRoot().isEmpty()) result[QStringLiteral("root")] = now->repoRoot();
                c->reply({{QStringLiteral("ok"), true}, {QStringLiteral("result"), result}});
            });
        };
        // A queue item's own worker, not asking for every check: narrowed as
        // its report's checks would be.
        if (workersItem && !req.value(QStringLiteral("full")).toBool())
            return narrowOr(call, workersItem->baseCommit, workersItem->worktree,
                            [c, wait, where = workersItem->worktree](const QString&) {
                if (wait || !c || c->closed()) return;
                c->reply({{QStringLiteral("ok"), true},
                          {QStringLiteral("result"), QJsonObject{{QStringLiteral("status"), QStringLiteral("running")},
                                                                 {QStringLiteral("root"), where}}}});
            }, full);
        full({});
        return;
    }

    static const QSet<QString> kPaneTargetedWindowActions = {
        QStringLiteral("pane_focus"),
        QStringLiteral("agent_ready"),
        QStringLiteral("agent_busy"),
        QStringLiteral("agent_done"),
        QStringLiteral("agent_idle"),
    };
    if (kPaneTargetedWindowActions.contains(action)) {
        DaemonSession* s = !paneId.isEmpty() ? findSessionByPaneId(paneId) : nullptr;
        DaemonClient* targetWin = s ? windowForSession(s, false) : nullptr;
        if (!targetWin) targetWin = activeWindowClient(false);
        forwardToWindow(conn, req, callerPaneId, {}, targetWin);
        return;
    }

    static const QSet<QString> kWindowActions = {
        QStringLiteral("focus_attention"),
    };
    if (kWindowActions.contains(action)) {
        forwardToWindow(conn, req, callerPaneId, {}, activeWindowClient(false));
        return;
    }

    conn->reply(ipcFail(QStringLiteral("Unknown command: %1").arg(action)));
}

} // namespace cortlandd
