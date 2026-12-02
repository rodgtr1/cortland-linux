#pragma once

#include "daemonprotocol.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

class Pty;
class QSocketNotifier;

namespace cortlandd {

class DaemonServer;

class DaemonClient : public QObject {
    Q_OBJECT
public:
    DaemonClient(int fd, DaemonServer* server);
    ~DaemonClient() override;

    void sendFrame(FrameType type, const QByteArray& payload = {});
    void sendJson(FrameType type, const QJsonObject& obj);
    void sendRaw(const QByteArray& encoded);
    void closeWhenFlushed();
    void closeNow();
    bool isClosed() const { return m_fd < 0; }
    int fd() const { return m_fd; }
    void flushSync(int timeoutMs = 2000);
    void detachForRawIO();

    bool handshaked() const { return m_handshaked; }
    void setHandshaked(bool ok) { m_handshaked = ok; }
    QString attachedSessionId() const { return m_attachedSessionId; }
    void setAttachedSessionId(const QString& id) { m_attachedSessionId = id; }

signals:
    void frameReceived(DaemonClient* client, Frame frame);
    void disconnected(DaemonClient* client);

private:
    void onReadable();
    void onWritable();
    void flush();

    int m_fd = -1;
    QSocketNotifier* m_readNotifier = nullptr;
    QSocketNotifier* m_writeNotifier = nullptr;
    QByteArray m_inbuf;
    QByteArray m_outbox;
    qsizetype m_outboxOffset = 0;
    bool m_closing = false;
    bool m_handshaked = false;
    QString m_attachedSessionId;
    static constexpr qsizetype kMaxOutbox = 32 * 1024 * 1024;
};

struct DaemonSession {
    QString id;
    Pty* pty = nullptr;
    ReplayBuffer replay;
    DaemonClient* attached = nullptr;
    QString spawnCwd;
    QJsonObject meta;
    qint64 createdAtMs = 0;
    int lastCols = 80;
    int lastRows = 24;
    int lastPixelWidth = 0;
    int lastPixelHeight = 0;
    bool exited = false;
    int exitCode = -1;
    qint64 exitedAtMs = 0;

    explicit DaemonSession(qsizetype replayCap) : replay(replayCap) {}
    ~DaemonSession();
};

class DaemonServer : public QObject {
    Q_OBJECT
public:
    explicit DaemonServer(const QString& socketPath = {}, int idleTimeoutMs = kDefaultIdleTimeoutMs,
                          qsizetype defaultReplayCapacity = kDefaultReplayCapacity,
                          int exitedRetentionMs = kDefaultExitedRetentionMs,
                          int maxRetainedExited = kMaxRetainedExitedSessions, QObject* parent = nullptr);
    ~DaemonServer() override;

    bool listen();
    // Connects to an existing v2+ cortlandd at m_socketPath, takes over all of
    // its sessions over SCM_RIGHTS, waits for it to release the socket, then
    // binds m_socketPath and serves the adopted sessions. If no daemon is
    // listening at m_socketPath, falls through to listen(). Returns false if
    // takeover fails (e.g. legacy v1 daemon or protocol error).
    bool takeoverAndListen();
    void close();
    QString socketPath() const { return m_socketPath; }
    QString buildId() const { return m_buildId; }
    QString lastError() const { return m_lastError; }
    int sessionCount() const { return int(m_sessions.size()); }
    int clientCount() const { return int(m_clients.size()); }

    // For unit tests: override the protocol version or build id advertised in HelloAck.
    void setProtocolVersionForTest(uint32_t version) { m_protocolVersion = version; }
    void setBuildIdForTest(const QString& id) { m_buildId = id; }

signals:
    void idleTimeout();
    void handoffComplete();

private:
    void onAccept();
    void onFrame(DaemonClient* client, Frame frame);
    void onClientDisconnected(DaemonClient* client);
    void handleHello(DaemonClient* client, const QByteArray& payload);
    void handleSpawn(DaemonClient* client, const QByteArray& payload);
    void handleAttach(DaemonClient* client, const QByteArray& payload);
    void handleInput(DaemonClient* client, const QByteArray& payload);
    void handleResize(DaemonClient* client, const QByteArray& payload);
    void handleKill(DaemonClient* client, const QByteArray& payload);
    void handleKillAll(DaemonClient* client);
    void handleList(DaemonClient* client);
    void handleHandoffRequest(DaemonClient* client, const QByteArray& payload);
    void onSessionOutput(const QString& sessionId, const QByteArray& data);
    void onSessionExited(const QString& sessionId, int exitCode);
    void destroySession(const QString& sessionId, bool terminateProcess);
    void pruneExitedSessions();
    void scheduleExitedPrune();
    void updateIdleTimer();
    QString generateSessionId() const;

    QString m_socketPath;
    int m_idleTimeoutMs = kDefaultIdleTimeoutMs;
    qsizetype m_defaultReplayCapacity = kDefaultReplayCapacity;
    int m_exitedRetentionMs = kDefaultExitedRetentionMs;
    int m_maxRetainedExited = kMaxRetainedExitedSessions;
    uint32_t m_protocolVersion = kProtocolVersion;
    QString m_buildId = cortlandd::buildId();
    int m_listenFd = -1;
    bool m_handoffInProgress = false;
    QSocketNotifier* m_acceptNotifier = nullptr;
    QHash<QString, DaemonSession*> m_sessions;
    QSet<DaemonClient*> m_clients;
    QTimer m_idleTimer;
    QTimer m_exitedPruneTimer;
    QString m_lastError;
};

} // namespace cortlandd
