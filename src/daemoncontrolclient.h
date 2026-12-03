#pragma once

#include "daemonprotocol.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QString>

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
public:
    explicit DaemonControlClient(QObject* parent = nullptr);
    ~DaemonControlClient() override;

    // Connects to `daemonSocketPath`, completes the v2 handshake, and sends
    // WindowAttach with a bounded timeout (`timeoutMs`). Returns true only
    // when cortlandd replies WindowAttachAck with ok == true and
    // ownsControlSocket == true. Returns false cleanly (closing the socket)
    // on error, legacy v1 daemon, Step-1 v2 daemon (Error "unknown frame type"),
    // or timeout so the caller can fall back to an in-process IpcServer.
    bool attach(const QString& daemonSocketPath, const QString& controlSocketPath, bool sessionAutoApprove = false,
                int timeoutMs = 2000);
    void detach();

    bool isAttached() const { return m_attached; }
    bool ownsControlSocket() const { return m_ownsControlSocket; }
    bool alreadyAttached() const { return m_alreadyAttached; }
    bool timedOut() const { return m_timedOut; }
    QString windowToken() const { return m_windowToken; }
    void setWindowToken(const QString& token) { m_windowToken = token; }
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
    void sendForwardResponse(int reqId, const QJsonObject& response);
    // Stores the window's effective approval modes (approval-mode and
    // approval-mode-sandbox) to send on remote WindowAttach / reconnect.
    // When already attached in remote mode, immediately pushes an
    // approval_mode WindowUpdate.
    void setApprovalMode(const QString& mode, const QString& sandboxMode = {});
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

private:
    bool attachInternal(const QString& daemonSocketPath, const QString& controlSocketPath, bool sessionAutoApprove,
                        int timeoutMs);
    void startAsyncIO();
    void drainBufferedFrames();
    void processFrame(const cortlandd::Frame& frame);
    bool sendAsync(const QByteArray& encoded);
    void onReadable();
    void onWritable();
    void flushOutbox();
    void closeSocket();
    void beginReconnect();
    void attemptReconnect();

    int m_fd = -1;
    bool m_attached = false;
    bool m_ownsControlSocket = false;
    bool m_alreadyAttached = false;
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
    static constexpr int kReconnectTimeoutMs = 5000;
};
