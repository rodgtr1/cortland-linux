#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <functional>

class QSocketNotifier;

// One client connection: a request line in, then either one reply line and
// a close, or (for `events`) a stream of lines until the client goes away.
class IpcConnection : public QObject {
    Q_OBJECT
public:
    // `requestTimeoutMs`: how long the client has to send its request line
    // before it's dropped; 0 for no limit.
    IpcConnection(int fd, QObject* parent, int requestTimeoutMs = 0);
    ~IpcConnection() override;

    // Sends one reply line and closes.
    void reply(const QJsonObject& response);
    // Turns the connection into an event stream. Returns false if the
    // client is gone.
    bool beginStream();
    // Writes one line to a stream; false if the client was dropped for being
    // slow or gone.
    bool streamLine(const QJsonObject& event);
    bool closed() const { return m_fd < 0; }
    // For a request that waits on a person: emits hungUp when the client
    // closes the connection fully. A half-close (both edit-gate clients send
    // their request and then shut their write side) doesn't count, only
    // POLLHUP, which needs both directions closed.
    void watchForHangup();
    // The connecting process, from SO_PEERCRED; 0 when unknown.
    qint64 peerPid() const { return m_peerPid; }
    void setPeerPid(qint64 pid) { m_peerPid = pid; }
    // Whether it came in on the sandbox socket: from inside a sandboxed pane,
    // whatever it claims (Automation limits what it may do).
    bool restricted() const { return m_restricted; }
    void setRestricted(bool on) { m_restricted = on; }

signals:
    void requestReady(IpcConnection* connection, const QByteArray& line);
    // The client fully hung up (not a half-close).
    void hungUp(IpcConnection* connection);

private:
    void onReadable();
    void close();
    bool writeAll(const QByteArray& data, int timeoutMs);

    int m_fd = -1;
    qint64 m_peerPid = 0;
    bool m_restricted = false;
    QSocketNotifier* m_notifier = nullptr;
    QByteArray m_buffer;
    bool m_gotRequest = false;
    bool m_streaming = false;
    class QTimer* m_hangupTimer = nullptr;
    class QTimer* m_deadline = nullptr;
};

// Cortland's control socket (docs/protocol.md §1): AF_UNIX at
// ~/.config/cortland/cortland.sock, owner-only, one JSON request per line.
class IpcServer : public QObject {
    Q_OBJECT
public:
    // `restricted`: the sandbox socket, mounted into sandboxed panes in place
    // of the real one; its connections are marked restricted.
    explicit IpcServer(const QString& path = {}, QObject* parent = nullptr, bool restricted = false);
    ~IpcServer() override;

    bool listen();
    QString path() const { return m_path; }
    // Connections open at once; more are refused (closed on accept).
    static constexpr int kDefaultMaxConnections = 256;
    // Time a client has to send its request line.
    static constexpr int kDefaultRequestTimeoutMs = 30000;
    void setLimits(int maxConnections, int requestTimeoutMs) {
        m_maxConnections = maxConnections;
        m_requestTimeoutMs = requestTimeoutMs;
    }
    int connectionCount() const { return m_connections; }

signals:
    void request(IpcConnection* connection, const QByteArray& line);

private:
    void onAcceptable();

    QString m_path;
    bool m_restricted = false;
    int m_fd = -1;
    QSocketNotifier* m_notifier = nullptr;
    int m_connections = 0;
    int m_maxConnections = kDefaultMaxConnections;
    int m_requestTimeoutMs = kDefaultRequestTimeoutMs;
};
