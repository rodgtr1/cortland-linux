#pragma once

#include "daemonprotocol.h"
#include "ptybackend.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <atomic>
#include <memory>

class QSocketNotifier;
class QTimer;
class RemoteTransport;

struct DaemonProbeResult {
    bool running = false;
    uint32_t protocolVersion = 0;
    QString buildId;
    bool legacyV1 = false;
    int legacySessionCount = 0;
    bool buildMismatch = false;
    QString error;
};

// PtyBackend implementation backed by a session in cortlandd over a Unix
// domain socket. Destroying a DaemonPty without calling closeSession() only
// detaches from cortlandd so the child process keeps running.
class DaemonPty : public PtyBackend {
    Q_OBJECT
public:
    explicit DaemonPty(QObject* parent = nullptr);
    ~DaemonPty() override;

    bool start(const QString& program, const QStringList& args, const QString& workingDirectory,
               const QStringList& environment, int cols, int rows, int pixelWidth, int pixelHeight) override;
    // Reattaches to an existing session in cortlandd. Replay output arrives
    // asynchronously via the `output` signal.
    bool attach(const QString& sessionId, int cols, int rows, int pixelWidth, int pixelHeight);

    // Asynchronous variants used by the GUI so opening, attaching, or
    // reattaching a pane never blocks the UI thread. Input written and resizes
    // requested while connecting() is true are buffered and flushed once
    // connected.
    void startAsync(const QString& program, const QStringList& args, const QString& workingDirectory,
                    const QStringList& environment, int cols, int rows, int pixelWidth, int pixelHeight);
    void attachAsync(const QString& sessionId, int cols, int rows, int pixelWidth, int pixelHeight);
    bool connecting() const { return m_connecting; }
    QByteArray takePendingInput();

    void write(const QByteArray& data) override;
    void write(const char* data, size_t len) override;
    void resize(int cols, int rows, int pixelWidth, int pixelHeight) override;
    pid_t pid() const override { return m_pid; }
    void setScopedToSelf(bool on) override { m_scoped = on; }
    bool scopedToSelf() const override { return m_scoped; }
    QString foregroundWorkingDirectory() const override;
    QString foregroundProcessName() const override;
    pid_t foregroundPgrp() const override;
    QString sessionId() const override { return m_sessionId; }
    bool isDaemonBacked() const override { return true; }
    bool isReplaying() const override { return m_replaying; }
    void closeSession() override;

    bool versionMismatch() const { return m_versionMismatch; }
    bool legacyDaemon() const { return m_legacyDaemon; }
    bool attachedExited() const { return m_attachedExited; }
    QJsonObject attachedAgentState() const { return m_attachedAgentState; }
    bool reconnecting() const { return m_reconnecting; }
    bool isPaused() const { return m_paused; }
    void pauseForDisplacement();
    void resumeFromDisplacement();
    QString lastError() const { return m_lastError; }
    void setSpawnMetadata(const QJsonObject& meta) { m_spawnMeta = meta; }
    QJsonObject spawnMetadata() const { return m_spawnMeta; }
    void setServerPrepare(bool on) { m_serverPrepare = on; }
    void setServerSpawnOptions(const QJsonObject& opts) { m_serverSpawnOpts = opts; }
    void setWindowToken(const QString& token) { m_windowToken = token; }
    // Attach (and reattach) without making a headless session an ordinary
    // one: for a view that shows it only for a while (the agent view).
    void setKeepHeadless(bool on) { m_keepHeadless = on; }
    bool keepHeadless() const { return m_keepHeadless; }
    QString windowToken() const { return m_windowToken; }
    void setProtocolVersionForTest(uint32_t v) { m_protocolVersion = v; }

    static QString defaultWindowToken();
    static void setDefaultWindowToken(const QString& token);

    static RemoteTransport* remoteTransport();
    static void setRemoteTransport(RemoteTransport* transport);
    static bool isRemoteMode();

    static QString socketPath();
    static void setSocketPathOverride(const QString& path);
    static QString controlSocketPathOverride();
    static void setControlSocketPathOverride(const QString& path);
    static bool ensureDaemonRunning(const QString& socketPathOverride = {}, QString* error = nullptr);
    static bool ensureDaemonRunningCancellable(const QString& socketPathOverride,
                                               const QString& controlSocketOverride,
                                               const QString& daemonBinOverride,
                                               bool allowAutoStart,
                                               QString* error = nullptr,
                                               const std::atomic<bool>* cancel = nullptr);
    static bool autoStartEnabled();
    static void setAutoStartEnabled(bool on);
    static QString daemonBinaryPath();
    static void setIoTimeoutMsForTest(int ms);
    static int ioTimeoutMs();
    static void setReplayTimeoutMsForTest(int ms);
    static int replayTimeoutMs();

    // Probes the daemon at `socketPathOverride` (or default socketPath()) without
    // starting or modifying it. For a legacy v1 daemon, performs a read-only v1
    // List to populate legacySessionCount. `quiet` (cortland doctor) skips
    // that List and the log line, so the probe is only a connect and a Hello.
    static DaemonProbeResult probeDaemon(const QString& socketPathOverride = {}, bool quiet = false);
    // Launches `cortlandd --socket <path> --takeover` and waits for the new
    // daemon to finish taking over on the socket.
    static bool takeoverDaemon(const QString& socketPathOverride = {}, QString* error = nullptr);
    static void resetTakeoverStateForTest();

    // Sends KillAll to cortlandd and says how far it got: Unreachable stopped
    // nothing; Unconfirmed was sent but not answered, so it may have.
    enum class KillAllResult { Ended, Unreachable, Unconfirmed };
    static KillAllResult endAllSessions(const QString& socketPathOverride = {}, QString* error = nullptr,
                                        bool* notRunning = nullptr);
    // endAllSessions for quitting: true if the daemon answered OK or was not
    // running.
    static bool killAllSessions(const QString& socketPathOverride = {}, QString* error = nullptr);
    // Sends Kill for a specific sessionId without attaching to it.
    static bool killSession(const QString& sessionId, const QString& socketPathOverride = {}, QString* error = nullptr);
    // `tabLayouts`, when given, gets the daemon's stored tab layouts
    // (SessionList.tabLayouts; empty from daemons that don't keep them).
    static bool listSessions(QJsonArray& out, const QString& socketPathOverride = {}, QString* error = nullptr,
                             QJsonArray* tabLayouts = nullptr);

signals:
    void started();
    void startFailed(const QString& error);
    void attached();
    void attachFailed(const QString& error);
    void reconnectedWithReplay();
    void replayDone();

private:
    bool connectAndHandshake(bool allowAutoStart);
    bool writeAllSync(const QByteArray& data, int timeoutMs);
    bool readFrameSync(cortlandd::Frame& out, int timeoutMs);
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
    // `expectedBytes`: the Attached reply's replayBytes, or -1 when unknown.
    void beginReplay(qint64 expectedBytes = -1);
    void finishReplay();
    void onReplayTimeout();
    void cancelReplay();

    int m_fd = -1;
    pid_t m_pid = -1;
    bool m_scoped = false;
    bool m_exited = false;
    bool m_closingSession = false;
    bool m_versionMismatch = false;
    bool m_legacyDaemon = false;
    bool m_attachedExited = false;
    bool m_connecting = false;
    bool m_reconnecting = false;
    bool m_reconnectInFlight = false;
    bool m_paused = false;
    // A Spawn the daemon rejected because another window took over at that
    // moment: sent again when this window takes back (Step 4a follow-up).
    struct PendingSpawn {
        QString program;
        QStringList args;
        QString workingDirectory;
        QStringList environment;
    };
    PendingSpawn m_lastSpawn;
    bool m_respawnOnResume = false;
    // The generation of a Spawn still in flight when the pane paused, so a
    // displaced rejection that arrives after the pause still counts.
    uint64_t m_pausedSpawnGen = 0;
    uint64_t m_spawnGen = 0;
    bool m_forceReplayOnReconnect = false;
    bool m_replaying = false;
    // Replay bytes still to come before muting ends; -1 when unknown.
    qint64 m_replayRemaining = -1;
    bool m_serverPrepare = false;
    bool m_remoteReconnectHooked = false;
    uint64_t m_asyncGen = 0;
    std::shared_ptr<std::atomic<bool>> m_cancelFlag;
    // Set only by closeSession(): a start worker that already put Spawn on
    // the wire kills the session it gets back instead of leaving it behind.
    std::shared_ptr<std::atomic<bool>> m_closeFlag;
    // The session an attachAsync() in flight is attaching to, so closing the
    // pane before Attached arrives still kills it.
    QString m_attachingSessionId;
    uint32_t m_protocolVersion = cortlandd::kProtocolVersion;
    int m_lastCols = 80;
    int m_lastRows = 24;
    int m_lastPixelWidth = 0;
    int m_lastPixelHeight = 0;
    QString m_sessionId;
    QString m_windowToken;
    bool m_keepHeadless = false;
    QString m_lastError;
    QJsonObject m_spawnMeta;
    QJsonObject m_serverSpawnOpts;
    QJsonObject m_attachedAgentState;
    QByteArray m_inbuf;
    QByteArray m_outbox;
    qsizetype m_outboxOffset = 0;
    QByteArray m_reconnectPendingInput;
    QSocketNotifier* m_readNotifier = nullptr;
    QSocketNotifier* m_writeNotifier = nullptr;
    QTimer* m_reconnectTimer = nullptr;
    QTimer* m_replayTimer = nullptr;
    QElapsedTimer m_reconnectDeadline;
    int m_reconnectBackoffMs = 20;
    static constexpr qsizetype kMaxPendingWrite = 64 << 20;
    static constexpr int kReconnectTimeoutMs = 5000;
    static constexpr int kDefaultReplayTimeoutMs = 3000;
};
