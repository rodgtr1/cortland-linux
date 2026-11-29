#include "http.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSocketNotifier>
#include <QTimer>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

void setNonBlocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

QByteArray jsonError(const QByteArray& msg) {
    return QJsonDocument(QJsonObject{{"ok", false}, {"error", QString::fromUtf8(msg)}})
        .toJson(QJsonDocument::Compact);
}

}  // namespace

// --- HttpConnection --------------------------------------------------------------

HttpConnection::HttpConnection(int fd, QObject* parent, int requestTimeoutMs)
    : QObject(parent), m_fd(fd) {
    setNonBlocking(fd);
    m_readNotifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(m_readNotifier, &QSocketNotifier::activated, this, &HttpConnection::onReadable);
    if (requestTimeoutMs > 0) {
        m_deadline = new QTimer(this);
        m_deadline->setSingleShot(true);
        connect(m_deadline, &QTimer::timeout, this, [this] {
            if (m_state == ParseState::Done || m_replied) return;
            m_state = ParseState::Done;
            closeFd();
            deleteLater();
        });
        m_deadline->start(requestTimeoutMs);
    }
}

HttpConnection::~HttpConnection() { closeFd(); }

void HttpConnection::closeFd() {
    if (m_fd < 0) return;
    if (m_readNotifier) m_readNotifier->setEnabled(false);
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    if (m_writeStall) m_writeStall->stop();
    if (m_deadline) m_deadline->stop();
    m_outbox.clear();
    m_outboxOffset = 0;
    ::close(m_fd);
    m_fd = -1;
}

QByteArray HttpConnection::statusReason(int status) {
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 413: return "Payload Too Large";
    case 415: return "Unsupported Media Type";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "Error";
    }
}

void HttpConnection::onReadable() {
    char buf[8192];
    while (m_fd >= 0) {
        const ssize_t n = ::recv(m_fd, buf, sizeof buf, 0);
        if (n > 0) {
            if (m_state == ParseState::Done) continue;  // discard trailing bytes
            m_inbuf.append(buf, n);
            processBuffer();
            if (m_fd < 0 || m_replied) return;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        // EOF or read error.
        if (m_readNotifier) m_readNotifier->setEnabled(false);
        if (m_streaming) {
            drop();
            return;
        }
        if (m_state != ParseState::Done) {
            // Client closed before finishing its request.
            closeFd();
            deleteLater();
        }
        return;
    }
}

void HttpConnection::failRequest(int status, const QByteArray& message) {
    m_state = ParseState::Done;
    if (m_deadline) m_deadline->stop();
    sendJson(status, jsonError(message));
}

bool HttpConnection::parseHeaders() {
    const qsizetype headerEnd = m_inbuf.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        if (m_inbuf.size() > kMaxHeaderBytes) {
            failRequest(400, "Request headers too large");
            return false;
        }
        return false;  // need more data
    }
    if (headerEnd > kMaxHeaderBytes) {
        failRequest(400, "Request headers too large");
        return false;
    }

    const QByteArray rawHeaders = m_inbuf.left(headerEnd);
    m_inbuf.remove(0, headerEnd + 4);

    const QList<QByteArray> lines = rawHeaders.split('\n');
    if (lines.isEmpty()) {
        failRequest(400, "Malformed request");
        return false;
    }
    QByteArray reqLine = lines.first();
    if (reqLine.endsWith('\r')) reqLine.chop(1);
    const QList<QByteArray> parts = reqLine.split(' ');
    if (parts.size() != 3 || parts[0].isEmpty() || parts[1].isEmpty() || !parts[2].startsWith("HTTP/1.")) {
        failRequest(400, "Malformed request line");
        return false;
    }
    m_req.method = parts[0];
    m_req.target = parts[1];
    const qsizetype q = m_req.target.indexOf('?');
    if (q >= 0) {
        m_req.path = m_req.target.left(q);
        m_req.query = m_req.target.mid(q + 1);
    } else {
        m_req.path = m_req.target;
        m_req.query.clear();
    }

    bool sawContentLength = false;
    for (int i = 1; i < lines.size(); ++i) {
        QByteArray line = lines[i];
        if (line.endsWith('\r')) line.chop(1);
        if (line.isEmpty()) continue;
        const qsizetype colon = line.indexOf(':');
        if (colon <= 0) {
            failRequest(400, "Malformed header");
            return false;
        }
        const QByteArray key = line.left(colon).trimmed().toLower();
        const QByteArray val = line.mid(colon + 1).trimmed();
        if (key == "content-length") {
            if (sawContentLength && m_req.headers.value(key) != val) {
                failRequest(400, "Conflicting Content-Length headers");
                return false;
            }
            sawContentLength = true;
        }
        if (m_req.headers.contains(key)) {
            // Security-sensitive headers must not be silently merged or overwritten.
            if (key == "origin" || key == "tailscale-user-login") {
                failRequest(400, "Duplicate header");
                return false;
            }
            m_req.headers[key] = m_req.headers[key] + ", " + val;
        } else {
            m_req.headers.insert(key, val);
        }
    }

    const QByteArray te = m_req.header("transfer-encoding").toLower();
    if (!te.isEmpty()) {
        // Accept chunked transfer encoding (e.g. Go's httputil.ReverseProxy).
        const QList<QByteArray> encodings = te.split(',');
        if (encodings.last().trimmed() != "chunked") {
            failRequest(400, "Unsupported Transfer-Encoding");
            return false;
        }
        m_chunked = true;
        m_state = ParseState::ChunkSize;
        return true;
    }

    if (sawContentLength) {
        bool ok = false;
        const qlonglong len = m_req.header("content-length").toLongLong(&ok);
        if (!ok || len < 0) {
            failRequest(400, "Invalid Content-Length");
            return false;
        }
        if (len > kMaxBodyBytes) {
            failRequest(413, "Request body too large");
            return false;
        }
        m_contentLength = qsizetype(len);
        if (m_contentLength == 0) {
            m_state = ParseState::Done;
        } else {
            m_req.body.reserve(m_contentLength);
            m_state = ParseState::FixedBody;
        }
        return true;
    }

    m_state = ParseState::Done;
    return true;
}

void HttpConnection::processBuffer() {
    while (m_fd >= 0 && !m_replied) {
        switch (m_state) {
        case ParseState::Headers:
            if (!parseHeaders()) return;
            break;

        case ParseState::FixedBody: {
            const qsizetype need = m_contentLength - m_req.body.size();
            const qsizetype take = qMin(need, m_inbuf.size());
            if (take > 0) {
                m_req.body.append(m_inbuf.constData(), take);
                m_inbuf.remove(0, take);
            }
            if (m_req.body.size() < m_contentLength) return;
            m_state = ParseState::Done;
            break;
        }

        case ParseState::ChunkSize: {
            const qsizetype crlf = m_inbuf.indexOf("\r\n");
            if (crlf < 0) {
                if (m_inbuf.size() > 1024) {
                    failRequest(400, "Malformed chunk size");
                }
                return;
            }
            QByteArray line = m_inbuf.left(crlf);
            m_inbuf.remove(0, crlf + 2);
            const qsizetype semi = line.indexOf(';');
            if (semi >= 0) line = line.left(semi);
            line = line.trimmed();
            bool ok = false;
            const qlonglong chunkLen = line.toLongLong(&ok, 16);
            if (!ok || chunkLen < 0) {
                failRequest(400, "Invalid chunk size");
                return;
            }
            if (chunkLen == 0) {
                m_state = ParseState::ChunkTrailers;
            } else {
                if (m_req.body.size() + chunkLen > kMaxBodyBytes) {
                    failRequest(413, "Request body too large");
                    return;
                }
                m_chunkRemaining = qsizetype(chunkLen);
                m_state = ParseState::ChunkData;
            }
            break;
        }

        case ParseState::ChunkData: {
            const qsizetype take = qMin(m_chunkRemaining, m_inbuf.size());
            if (take > 0) {
                m_req.body.append(m_inbuf.constData(), take);
                m_inbuf.remove(0, take);
                m_chunkRemaining -= take;
            }
            if (m_chunkRemaining > 0) return;
            m_state = ParseState::ChunkCrlf;
            break;
        }

        case ParseState::ChunkCrlf: {
            if (m_inbuf.size() < 2) return;
            if (!m_inbuf.startsWith("\r\n")) {
                failRequest(400, "Malformed chunk terminator");
                return;
            }
            m_inbuf.remove(0, 2);
            m_state = ParseState::ChunkSize;
            break;
        }

        case ParseState::ChunkTrailers: {
            if (m_inbuf.startsWith("\r\n")) {
                m_inbuf.remove(0, 2);
                m_state = ParseState::Done;
                break;
            }
            const qsizetype end = m_inbuf.indexOf("\r\n\r\n");
            if (end < 0) {
                if (m_inbuf.size() > kMaxHeaderBytes) {
                    failRequest(400, "Chunk trailers too large");
                }
                return;
            }
            m_inbuf.remove(0, end + 4);
            m_state = ParseState::Done;
            break;
        }

        case ParseState::Done:
            if (m_deadline) m_deadline->stop();
            // Pause reading until either a reply is sent or SSE begins, so a
            // client that half-closes after sending its request still gets its
            // response.
            if (m_readNotifier) m_readNotifier->setEnabled(false);
            m_inbuf.clear();
            emit requestReady(this, m_req);
            return;
        }
    }
}

bool HttpConnection::flush() {
    while (m_fd >= 0 && pendingWrite() > 0) {
        const ssize_t n =
            ::send(m_fd, m_outbox.constData() + m_outboxOffset, size_t(pendingWrite()), MSG_NOSIGNAL);
        if (n > 0) {
            m_outboxOffset += n;
            if (m_writeStall && m_writeStall->isActive()) m_writeStall->start();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        return false;
    }
    if (m_fd < 0) return false;
    if (pendingWrite() == 0) {
        m_outbox.clear();
        m_outboxOffset = 0;
        if (m_writeNotifier) m_writeNotifier->setEnabled(false);
        if (m_writeStall) m_writeStall->stop();
        return true;
    }
    if (m_outboxOffset > (1 << 20)) {
        m_outbox.remove(0, m_outboxOffset);
        m_outboxOffset = 0;
    }
    if (!m_writeNotifier) {
        m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
        connect(m_writeNotifier, &QSocketNotifier::activated, this, &HttpConnection::onWritable);
    }
    m_writeNotifier->setEnabled(true);
    if (!m_writeStall) {
        m_writeStall = new QTimer(this);
        m_writeStall->setSingleShot(true);
        connect(m_writeStall, &QTimer::timeout, this, &HttpConnection::onWriteStalled);
    }
    if (!m_writeStall->isActive()) m_writeStall->start(kWriteTimeoutMs);
    return true;
}

bool HttpConnection::writeAll(const QByteArray& data) {
    if (m_fd < 0) return false;
    m_outbox.append(data);
    return flush();
}

void HttpConnection::onWritable() {
    const bool ok = flush();
    if (m_replied) {
        if (!ok || pendingWrite() == 0) finish();
    } else if (!ok) {
        drop();
    }
}

void HttpConnection::onWriteStalled() {
    if (m_replied) finish();
    else drop();
}

void HttpConnection::finish() {
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    if (m_writeStall) m_writeStall->stop();
    closeFd();
    deleteLater();
}

void HttpConnection::drop() {
    if (m_fd < 0) return;
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    if (m_writeStall) m_writeStall->stop();
    ::shutdown(m_fd, SHUT_RDWR);
    closeFd();
    emit disconnected(this);
    deleteLater();
}

void HttpConnection::sendResponse(int status, const QByteArray& contentType, const QByteArray& body,
                                  const HttpHeaderList& extraHeaders) {
    if (m_replied) return;
    m_replied = true;
    if (m_deadline) m_deadline->stop();
    if (m_readNotifier) m_readNotifier->setEnabled(false);

    QByteArray resp;
    resp.reserve(256 + body.size());
    resp.append("HTTP/1.1 ");
    resp.append(QByteArray::number(status));
    resp.append(' ');
    resp.append(statusReason(status));
    resp.append("\r\n");
    if (!contentType.isEmpty()) {
        resp.append("Content-Type: ");
        resp.append(contentType);
        resp.append("\r\n");
    }
    resp.append("Content-Length: ");
    resp.append(QByteArray::number(body.size()));
    resp.append("\r\nConnection: close\r\n");
    for (const auto& h : extraHeaders) {
        resp.append(h.first);
        resp.append(": ");
        resp.append(h.second);
        resp.append("\r\n");
    }
    resp.append("\r\n");
    resp.append(body);

    if (m_fd < 0 || !writeAll(resp) || pendingWrite() == 0) finish();
}

void HttpConnection::sendJson(int status, const QByteArray& jsonBody, const HttpHeaderList& extraHeaders) {
    sendResponse(status, "application/json", jsonBody, extraHeaders);
}

void HttpConnection::sendEmpty(int status, const HttpHeaderList& extraHeaders) {
    sendResponse(status, {}, {}, extraHeaders);
}

bool HttpConnection::beginSse(const HttpHeaderList& extraHeaders) {
    if (m_fd < 0 || m_replied) return false;
    m_streaming = true;
    if (m_deadline) m_deadline->stop();
    // Re-enable reading so client EOF closes the stream and upstream socket.
    if (m_readNotifier) m_readNotifier->setEnabled(true);

    QByteArray head;
    head.append("HTTP/1.1 200 OK\r\n");
    head.append("Content-Type: text/event-stream\r\n");
    head.append("Cache-Control: no-cache\r\n");
    head.append("X-Accel-Buffering: no\r\n");
    head.append("Connection: close\r\n");
    for (const auto& h : extraHeaders) {
        head.append(h.first);
        head.append(": ");
        head.append(h.second);
        head.append("\r\n");
    }
    head.append("\r\n");
    if (!writeAll(head)) {
        drop();
        return false;
    }
    return true;
}

bool HttpConnection::sendSse(const QByteArray& bytes) {
    if (m_fd < 0 || m_replied || !m_streaming) return false;
    if (pendingWrite() + bytes.size() > kMaxStreamBacklog || !writeAll(bytes)) {
        drop();
        return false;
    }
    return true;
}

// --- HttpServer ------------------------------------------------------------------

HttpServer::HttpServer(const QString& socketPath, uid_t allowedUid, QObject* parent)
    : QObject(parent), m_path(socketPath), m_allowedUid(allowedUid) {}

HttpServer::~HttpServer() { stop(); }

bool HttpServer::listen() {
    if (m_fd >= 0) return true;
    const QString dir = QFileInfo(m_path).absolutePath();
    if (!QDir().mkpath(dir)) return false;
    if (::chmod(QFile::encodeName(dir).constData(), 0700) != 0) return false;

    const QByteArray path = QFile::encodeName(m_path);
    ::unlink(path.constData());

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.isEmpty() || size_t(path.size()) >= sizeof(addr.sun_path)) return false;
    memcpy(addr.sun_path, path.constData(), size_t(path.size()));

    m_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (m_fd < 0) return false;
    if (::bind(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::chmod(path.constData(), 0600) != 0 || ::listen(m_fd, 16) != 0) {
        ::close(m_fd);
        m_fd = -1;
        ::unlink(path.constData());
        return false;
    }

    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &HttpServer::onAcceptable);
    return true;
}

void HttpServer::stop() {
    if (m_notifier) {
        m_notifier->setEnabled(false);
        delete m_notifier;
        m_notifier = nullptr;
    }
    if (m_fd >= 0) {
        ::shutdown(m_fd, SHUT_RDWR);
        ::close(m_fd);
        m_fd = -1;
        ::unlink(QFile::encodeName(m_path).constData());
    }
}

void HttpServer::onAcceptable() {
    while (m_fd >= 0) {
        const int fd = ::accept4(m_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) {
            if (errno == EINTR) continue;
            return;
        }
        // Only the allowed UID (root / tailscaled in production) may connect.
        ucred cred{};
        socklen_t len = sizeof cred;
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != m_allowedUid) {
            ::close(fd);
            continue;
        }
        if (m_connections >= m_maxConnections) {
            ::close(fd);
            continue;
        }
        auto* c = new HttpConnection(fd, this, m_requestTimeoutMs);
        ++m_connections;
        connect(c, &QObject::destroyed, this, [this] { --m_connections; });
        connect(c, &HttpConnection::requestReady, this, &HttpServer::request);
    }
}
