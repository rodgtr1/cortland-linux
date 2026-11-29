#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPair>
#include <QString>
#include <sys/types.h>

class QSocketNotifier;
class QTimer;

struct HttpRequest {
    QByteArray method;
    QByteArray target;  // raw request target, e.g. "/v1/events?pane_id=123"
    QByteArray path;    // target before '?'
    QByteArray query;   // target after '?' (empty if none)
    QHash<QByteArray, QByteArray> headers;  // lowercased header names
    QByteArray body;

    bool hasHeader(const QByteArray& lowerName) const { return headers.contains(lowerName); }
    QByteArray header(const QByteArray& lowerName) const { return headers.value(lowerName); }
};

using HttpHeaderList = QList<QPair<QByteArray, QByteArray>>;

// One HTTP/1.1 connection on an AF_UNIX socket. Reads a single request
// (supporting Content-Length and Transfer-Encoding: chunked), then either
// sends one response with Connection: close, or upgrades to an SSE stream.
class HttpConnection : public QObject {
    Q_OBJECT
public:
    static constexpr qsizetype kMaxHeaderBytes = 64 * 1024;
    static constexpr qsizetype kMaxBodyBytes = 4 * 1024 * 1024;
    static constexpr qsizetype kMaxStreamBacklog = 4 * 1024 * 1024;
    static constexpr int kDefaultRequestTimeoutMs = 10000;
    static constexpr int kWriteTimeoutMs = 10000;

    HttpConnection(int fd, QObject* parent, int requestTimeoutMs = kDefaultRequestTimeoutMs);
    ~HttpConnection() override;

    void sendResponse(int status, const QByteArray& contentType, const QByteArray& body,
                      const HttpHeaderList& extraHeaders = {});
    void sendJson(int status, const QByteArray& jsonBody, const HttpHeaderList& extraHeaders = {});
    void sendEmpty(int status, const HttpHeaderList& extraHeaders = {});

    // Switches the connection to text/event-stream. Returns false if gone.
    bool beginSse(const HttpHeaderList& extraHeaders = {});
    // Writes raw SSE bytes (e.g. "data: {...}\n\n" or ": keepalive\n\n").
    bool sendSse(const QByteArray& bytes);

    bool closed() const { return m_fd < 0 || m_replied; }
    qsizetype pendingWrite() const { return m_outbox.size() - m_outboxOffset; }

signals:
    void requestReady(HttpConnection* connection, const HttpRequest& request);
    void disconnected(HttpConnection* connection);

private:
    enum class ParseState { Headers, FixedBody, ChunkSize, ChunkData, ChunkCrlf, ChunkTrailers, Done };

    void onReadable();
    void processBuffer();
    bool parseHeaders();
    void failRequest(int status, const QByteArray& message);
    void closeFd();
    bool writeAll(const QByteArray& data);
    bool flush();
    void onWritable();
    void onWriteStalled();
    void finish();
    void drop();

    static QByteArray statusReason(int status);

    int m_fd = -1;
    QSocketNotifier* m_readNotifier = nullptr;
    QSocketNotifier* m_writeNotifier = nullptr;
    QTimer* m_deadline = nullptr;
    QTimer* m_writeStall = nullptr;

    ParseState m_state = ParseState::Headers;
    QByteArray m_inbuf;
    HttpRequest m_req;
    qsizetype m_contentLength = 0;
    qsizetype m_chunkRemaining = 0;
    bool m_chunked = false;
    bool m_streaming = false;
    bool m_replied = false;

    QByteArray m_outbox;
    qsizetype m_outboxOffset = 0;
};

// Minimal HTTP/1.1 server listening on an AF_UNIX socket, verifying peer UID
// with SO_PEERCRED before accepting any request.
class HttpServer : public QObject {
    Q_OBJECT
public:
    static constexpr int kDefaultMaxConnections = 256;

    // `allowedUid` defaults to 0 (root / tailscaled). Tests may pass getuid().
    explicit HttpServer(const QString& socketPath, uid_t allowedUid = 0, QObject* parent = nullptr);
    ~HttpServer() override;

    bool listen();
    void stop();
    bool isListening() const { return m_fd >= 0; }
    QString socketPath() const { return m_path; }
    uid_t allowedUid() const { return m_allowedUid; }
    int connectionCount() const { return m_connections; }

    void setRequestTimeoutMs(int ms) { m_requestTimeoutMs = ms; }
    void setMaxConnections(int n) { m_maxConnections = n; }

signals:
    void request(HttpConnection* connection, const HttpRequest& request);

private:
    void onAcceptable();

    QString m_path;
    uid_t m_allowedUid = 0;
    int m_fd = -1;
    QSocketNotifier* m_notifier = nullptr;
    int m_connections = 0;
    int m_maxConnections = kDefaultMaxConnections;
    int m_requestTimeoutMs = HttpConnection::kDefaultRequestTimeoutMs;
};
