#pragma once

#include "daemonprotocol.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <memory>

class QSocketNotifier;
class QTimer;

// Persistent window-level control channel between the Cortland GUI and
// cortlandd (docs/cortlandd.md, Milestone 2). Receives live StateEvent pushes
// and ForwardRequest GUI commands, and sends WindowUpdate and ForwardResponse
// frames.
class DaemonControlClient : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool pendingTakeover READ pendingTakeover NOTIFY takeoverStateChanged)
    Q_PROPERTY(bool takeoverSupported READ supportsTakeover NOTIFY takeoverStateChanged)
    Q_PROPERTY(QString conflictWindowLabel READ conflictWindowLabel NOTIFY takeoverStateChanged)
    Q_PROPERTY(QString targetName READ targetName NOTIFY takeoverStateChanged)
    Q_PROPERTY(bool takeoverBusy READ takeoverBusy NOTIFY takeoverStateChanged)
    Q_PROPERTY(QString takeoverError READ takeoverError NOTIFY takeoverStateChanged)
    Q_PROPERTY(bool displaced READ isDisplaced NOTIFY displacedChanged)
    Q_PROPERTY(QString displacedByLabel READ displacedByLabel NOTIFY displacedChanged)
    Q_PROPERTY(bool displacedByRemote READ displacedByRemote NOTIFY displacedChanged)
    // The approval mode the attached remote cortlandd enforces (Step 4b);
    // empty when unknown (local daemon, or a daemon without multi_window).
    Q_PROPERTY(QString hostApprovalMode READ hostApprovalMode NOTIFY hostApprovalModeChanged)
    // Attached side by side with other windows (multiAttach on a daemon that
    // advertises multi_window).
    Q_PROPERTY(bool attachedAlongside READ attachedAlongside NOTIFY takeoverStateChanged)
    // Step 4c: the attached window's daemon can also attach this window
    // alongside it, so the prompt offers Attach alongside / Take over.
    Q_PROPERTY(bool multiAttachSupported READ supportsMultiAttach NOTIFY takeoverStateChanged)
    // The in-flight attach (takeoverBusy) is an Attach alongside.
    Q_PROPERTY(bool alongsideBusy READ alongsideBusy NOTIFY takeoverStateChanged)
public:
    explicit DaemonControlClient(QObject* parent = nullptr);
    ~DaemonControlClient() override;

    // Connects to `daemonSocketPath`, completes the v2 handshake, and sends
    // WindowAttach with a bounded timeout (`timeoutMs`). Returns true only
    // when cortlandd replies WindowAttachAck with ok == true and
    // ownsControlSocket == true. Returns false cleanly (closing the socket)
    // on error, incompatible protocol, Step-1 v2 daemon (Error "unknown frame type"),
    // or timeout so the caller can fall back to an in-process IpcServer.
    bool attach(const QString& daemonSocketPath, const QString& controlSocketPath, bool sessionAutoApprove = false,
                int timeoutMs = 2000, bool takeover = false);
    void detach();

    // Asynchronous takeover (off the UI thread): sends WindowAttach with
    // takeover: true using the stored socket/options. Used both for the
    // initial conflict prompt ("Take over here") and the displaced banner
    // ("Take back here").
    void startTakeover(int timeoutMs = 5000);
    Q_INVOKABLE void requestTakeover();
    // Step 4c: the prompt's "Attach alongside": sends WindowAttach with
    // multiAttach: true off the UI thread, and keeps multiAttach for every
    // reconnect after it. Emits alongsideFinished.
    void startAttachAlongside(int timeoutMs = 5000);
    Q_INVOKABLE void requestAttachAlongside();
    bool alongsideBusy() const { return m_takeoverInFlight && m_alongsideInFlight; }

    bool isAttached() const { return m_attached; }
    bool ownsControlSocket() const { return m_ownsControlSocket; }
    bool alreadyAttached() const { return m_alreadyAttached; }
    bool supportsTakeover() const { return m_supportsTakeover; }
    bool supportsMultiAttach() const { return m_supportsMultiAttach; }
    // Step 4b: attach alongside an already attached window instead of being
    // rejected (sends multiAttach: true on WindowAttach and every reconnect).
    void setMultiAttach(bool on) { m_multiAttach = on; }
    bool multiAttach() const { return m_multiAttach; }
    // Attaches from now on as a window from before cortlandd ran any checks,
    // which checks every pane it shows (docs/cortlandd.md, "Checks for
    // Headless Workers").
    static void setChecksAllForTesting(bool on);
    QString hostApprovalMode() const { return m_hostApprovalMode; }
    bool attachedAlongside() const { return m_multiAttach && m_attached && hasCapability(QStringLiteral("multi_window")); }
    QJsonObject attachedWindow() const { return m_attachedWindow; }
    QString conflictWindowLabel() const;
    bool displacedPrevious() const { return m_displacedPrevious; }
    QJsonObject previousWindow() const { return m_previousWindow; }
    QString windowId() const { return m_windowId; }
    bool pendingTakeover() const { return m_pendingTakeover; }
    void setPendingTakeover(bool on);
    bool takeoverBusy() const { return m_takeoverInFlight; }
    QString takeoverError() const { return m_takeoverError; }
    QString targetName() const { return m_targetName; }
    void setTargetName(const QString& name);
    bool isDisplaced() const { return m_displaced; }
    QString displacedByLabel() const { return m_displacedByLabel; }
    bool displacedByRemote() const { return m_displacedByRemote; }
    qint64 displacedAtMs() const { return m_displacedAtMs; }
    bool timedOut() const { return m_timedOut; }
    QString windowToken() const { return m_windowToken; }
    void setWindowToken(const QString& token) { m_windowToken = token; }
    QString windowLabel() const { return m_windowLabel; }
    void setWindowLabel(const QString& label) { m_windowLabel = label; }
    static QString defaultWindowLabel(bool remote);
    QStringList capabilities() const { return m_capabilities; }
    bool hasCapability(const QString& cap) const { return m_capabilities.contains(cap); }
    QJsonObject tools() const { return m_tools; }
    bool hasTool(const QString& name, bool defaultValue = true) const {
        return m_tools.contains(name) ? m_tools.value(name).toBool(defaultValue) : defaultValue;
    }
    QJsonObject snapshot() const { return m_snapshot; }
    QString lastError() const { return m_lastError; }

    // Non-blocking check whether a live listener is currently accepting on `controlSocketPath`.
    static bool isControlSocketAlive(const QString& controlSocketPath);

    // Retries WindowAttach asynchronously in the background (without blocking
    // the UI) when an initial attach timed out against a live daemon that owns
    // the control socket. Emits reattached(snapshot) once attached.
    void startBackgroundAttach(const QString& daemonSocketPath, const QString& controlSocketPath,
                               bool sessionAutoApprove = false);

    void setReconnectTimeoutMs(int ms) { m_reconnectTimeoutMs = std::max(50, ms); }
    // Attempts to start cortlandd (via DaemonPty::ensureDaemonRunning) and
    // re-attach the window control channel within `timeoutMs`. Emits
    // reattached(snapshot) and returns true on success; returns false so the
    // caller can fall back to an in-process IpcServer.
    bool attemptRestartAndReattach(int timeoutMs = 2000);
    // Asynchronous dead-daemon recovery: restarts cortlandd and re-attaches off
    // the UI thread. Emits reattached(snapshot) + restartFinished(true) on
    // success, or restartFinished(false) on failure (with lastError(),
    // alreadyAttached(), timedOut() populated).
    void startRestartAndReattach(int timeoutMs = 2000);

    void sendWindowUpdate(const QJsonObject& update);
    // A tab's split layout for cortlandd to keep ({tree, activePane, title,
    // sessions: {paneId: sessionId}}), so the tab's sessions reopen together.
    // Sent only when it changed, and again after every (re)attach; a layout
    // with no sessions, or forgetTabLayout, drops the tab. Daemons that don't
    // keep layouts ignore it.
    Q_INVOKABLE void setTabLayout(const QString& tabId, const QVariantMap& layout);
    Q_INVOKABLE void forgetTabLayout(const QString& tabId);
    void sendForwardResponse(int reqId, const QJsonObject& response);
    // Stores the window's effective approval modes (approval-mode and
    // approval-mode-sandbox) to send on remote WindowAttach / reconnect.
    // When already attached in remote mode, immediately pushes an
    // approval_mode WindowUpdate.
    // `force` sends the update even when the modes are unchanged (an explicit
    // pick that matches this window's stored mode but not the host's).
    void setApprovalMode(const QString& mode, const QString& sandboxMode = {}, bool force = false);
    // From the UI: the user explicitly picked `mode`. Emits
    // approvalModeRequested so the owner can compute the sandbox mode.
    Q_INVOKABLE void requestApprovalMode(const QString& mode);
    QString approvalMode() const { return m_approvalMode; }
    QString sandboxApprovalMode() const { return m_sandboxApprovalMode; }
    // Optional provider returning {tasks: [...], parentOf: {...}} for migrating
    // in-flight local tasks to a freshly upgraded 2b daemon during WindowAttach.
    void setInitialTasksProvider(std::function<QJsonObject()> provider) {
        m_initialTasksProvider = std::move(provider);
    }

signals:
    void stateEvent(const QJsonObject& event);
    void forwardRequest(int reqId, bool restricted, qint64 peerPid, const QString& callerPane,
                        const QJsonObject& request);
    void reattached(const QJsonObject& snapshot);
    void restartFinished(bool ok);
    void disconnected();
    void displaced(const QString& byLabel, bool byRemote, qint64 atMs);
    void displacedChanged();
    void takeoverStateChanged();
    void takeoverFinished(bool ok, const QString& previousLabel, bool wasDisplaced);
    // Attach alongside finished; `otherLabel` is the window already attached.
    void alongsideFinished(bool ok, const QString& otherLabel);
    void hostApprovalModeChanged(const QString& mode, const QString& changedBy);
    void approvalModeRequested(const QString& mode);

private:
    bool attachInternal(const QString& daemonSocketPath, const QString& controlSocketPath, bool sessionAutoApprove,
                        int timeoutMs, bool takeover);
    void startAsyncIO();
    void drainBufferedFrames();
    void processFrame(const cortlandd::Frame& frame);
    bool sendAsync(const QByteArray& encoded);
    void onReadable();
    void onWritable();
    void flushOutbox();
    void closeSocket();
    void beginReconnect();
    void startAttachChoice(bool alongside, int timeoutMs);
    void attemptReconnect();
    void afterAttach();
    void sendApprovalModeUpdate();
    void setHostApprovalMode(const QString& mode, const QString& changedBy);

    int m_fd = -1;
    bool m_attached = false;
    bool m_ownsControlSocket = false;
    bool m_alreadyAttached = false;
    bool m_supportsTakeover = false;
    bool m_supportsMultiAttach = false;
    bool m_multiAttach = false;
    bool m_everAttached = false;
    bool m_approvalModeDirty = false;
    QString m_hostApprovalMode;
    bool m_displacedPrevious = false;
    bool m_pendingTakeover = false;
    bool m_takeoverInFlight = false;
    bool m_alongsideInFlight = false;
    bool m_displaced = false;
    bool m_displacedByRemote = false;
    qint64 m_displacedAtMs = 0;
    bool m_timedOut = false;
    bool m_detaching = false;
    bool m_sessionAutoApprove = false;
    bool m_reconnectInFlight = false;
    bool m_restarting = false;
    bool m_remoteReconnectHooked = false;
    uint64_t m_asyncGen = 0;
    std::shared_ptr<std::atomic<bool>> m_cancelFlag;
    QString m_daemonSocketPath;
    QString m_controlSocketPath;
    QString m_windowToken;
    QString m_windowId;
    QString m_windowLabel;
    QString m_targetName;
    QString m_takeoverError;
    QString m_displacedByLabel;
    QJsonObject m_attachedWindow;
    QJsonObject m_previousWindow;
    QString m_approvalMode;
    QString m_sandboxApprovalMode;
    QStringList m_capabilities;
    QJsonObject m_tools;
    QString m_lastError;
    QJsonObject m_snapshot;
    QByteArray m_inbuf;
    QByteArray m_outbox;
    qsizetype m_outboxOffset = 0;
    QSocketNotifier* m_readNotifier = nullptr;
    QSocketNotifier* m_writeNotifier = nullptr;
    QTimer* m_reconnectTimer = nullptr;
    QElapsedTimer m_reconnectDeadline;
    int m_reconnectBackoffMs = 30;
    int m_reconnectTimeoutMs = kReconnectTimeoutMs;
    std::function<QJsonObject()> m_initialTasksProvider;
    QHash<QString, QJsonObject> m_tabLayouts;  // last layout per tab id, resent on attach
    void sendTabLayout(const QString& tabId, const QJsonObject& layout);
    static constexpr int kReconnectTimeoutMs = 5000;
};
