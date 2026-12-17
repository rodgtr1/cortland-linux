#include "apiserver.h"

#include "config.h"
#include "pathutil.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QNetworkInterface>
#include <QPointer>
#include <QTimer>
#include <QUrlQuery>
#include <sys/stat.h>

namespace api {

namespace {

QByteArray jsonError(const QString& msg) {
    return QJsonDocument(QJsonObject{{"ok", false}, {"error", msg}}).toJson(QJsonDocument::Compact);
}

QString sanitizeLogField(QString s) {
    s.replace('\r', ' ');
    s.replace('\n', ' ');
    s.replace('\t', ' ');
    return s.trimmed();
}

}  // namespace

QString ApiServer::defaultUpstreamSocketPath() {
    if (qEnvironmentVariableIsSet("CORTLAND_SOCKET_PATH")) {
        const QString env = qEnvironmentVariable("CORTLAND_SOCKET_PATH");
        if (!env.isEmpty()) return env;
    }
    return pathutil::configDir() + QStringLiteral("/cortland.sock");
}

ApiServer::ApiServer(const ServerOptions& options, QObject* parent)
    : QObject(parent), m_opts(options) {
    if (m_opts.upstreamSocketPath.isEmpty()) m_opts.upstreamSocketPath = defaultUpstreamSocketPath();
    if (m_opts.configPath.isEmpty()) m_opts.configPath = pathutil::configPath();
    if (m_opts.logPath.isEmpty()) m_opts.logPath = pathutil::stateDir() + QStringLiteral("/api.log");
    if (m_opts.tokenPath.isEmpty()) m_opts.tokenPath = defaultApiTokenPath();
    if (!m_opts.ownAddressesFn) m_opts.ownAddressesFn = [] { return QNetworkInterface::allAddresses(); };

    m_config = new Config(m_opts.configPath, this);
    m_ownerResolver = new OwnerLoginResolver(this);
    m_ownerResolver->setRetryIntervalMs(m_opts.ownerRetryIntervalMs);
    if (m_opts.ownerLookupFn) m_ownerResolver->setLookupFn(m_opts.ownerLookupFn);

    m_http = new HttpServer(m_opts.listenSocketPath, m_opts.allowedPeerUid, this);
    m_http->setRequestTimeoutMs(m_opts.requestTimeoutMs);
    connect(m_http, &HttpServer::request, this, &ApiServer::handleRequest);
}

ApiServer::~ApiServer() { stop(); }

bool ApiServer::start() {
    // No token, no requests: refuse to start rather than answer 401 forever.
    if (ensureApiToken(m_opts.tokenPath).isEmpty()) return false;
    if (!m_http->listen()) return false;
    m_ownerResolver->start();
    return true;
}

void ApiServer::stop() {
    if (m_ownerResolver) m_ownerResolver->stop();
    if (m_http) m_http->stop();
}

bool ApiServer::isListening() const { return m_http && m_http->isListening(); }

QString ApiServer::listenSocketPath() const { return m_http ? m_http->socketPath() : QString(); }

void ApiServer::handleRequest(HttpConnection* conn, const HttpRequest& req) {
    const CheckResult check = checkRequest(req,
                                           m_config->remoteAllowedLogins(),
                                           m_ownerResolver->ownerLogin(),
                                           m_config->remoteAllowedOrigins(),
                                           // Read each time, so a rotated token
                                           // takes effect without a restart.
                                           readApiToken(m_opts.tokenPath),
                                           m_opts.ownAddressesFn());
    if (!check.allowed) {
        conn->sendJson(check.status, jsonError(QString::fromUtf8(check.error)), check.corsHeaders);
        return;
    }
    if (check.isPreflight) {
        conn->sendEmpty(204, check.corsHeaders);
        return;
    }

    if (req.method == "GET" && req.path == "/v1/health") {
        handleHealth(conn, check.corsHeaders);
        return;
    }
    if (req.method == "POST" && req.path == "/v1/command") {
        handleCommand(conn, req, check.login, check.corsHeaders);
        return;
    }
    if (req.method == "GET" && req.path == "/v1/events") {
        handleEvents(conn, req, check.corsHeaders);
        return;
    }

    conn->sendJson(404, jsonError(QStringLiteral("Not found")), check.corsHeaders);
}

void ApiServer::handleHealth(HttpConnection* conn, const HttpHeaderList& cors) {
    auto* sock = new QLocalSocket(this);
    auto* timer = new QTimer(sock);
    timer->setSingleShot(true);
    QPointer<HttpConnection> connPtr(conn);
    auto done = std::make_shared<bool>(false);

    auto finish = [sock, timer, connPtr, cors, done](bool running) {
        if (*done) return;
        *done = true;
        timer->stop();
        sock->abort();
        sock->deleteLater();
        if (connPtr && !connPtr->closed()) {
            const QByteArray body =
                QJsonDocument(QJsonObject{{"ok", true}, {"cortland_running", running}})
                    .toJson(QJsonDocument::Compact);
            connPtr->sendJson(200, body, cors);
        }
    };

    connect(sock, &QLocalSocket::connected, sock, [finish] { finish(true); });
    connect(sock, &QLocalSocket::errorOccurred, sock,
            [finish](QLocalSocket::LocalSocketError) { finish(false); });
    connect(timer, &QTimer::timeout, sock, [finish] { finish(false); });
    connect(conn, &QObject::destroyed, sock, [finish] { finish(false); });

    timer->start(2000);
    sock->connectToServer(m_opts.upstreamSocketPath);
}

void ApiServer::handleCommand(HttpConnection* conn, const HttpRequest& req, const QString& login,
                              const HttpHeaderList& cors) {
    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(req.body, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        conn->sendJson(400, jsonError(QStringLiteral("Invalid JSON object")), cors);
        return;
    }

    QJsonObject obj = doc.object();
    const QString action = obj.value("action").toString();
    if (action.isEmpty()) {
        conn->sendJson(400, jsonError(QStringLiteral("Missing action")), cors);
        return;
    }
    if (action == QLatin1String("events") || action == QLatin1String("show_diff")) {
        conn->sendJson(400,
                       jsonError(QStringLiteral("Action not allowed on /v1/command: %1").arg(action)),
                       cors);
        return;
    }

    int upstreamTimeoutMs = kDefaultCommandTimeoutMs;
    if (action.startsWith(QLatin1String("wait_"))) {
        int requestedMs = 30000;
        if (obj.contains("timeout_ms")) {
            const int v = obj.value("timeout_ms").toInt(30000);
            if (v > kMaxWaitTimeoutMs) {
                obj["timeout_ms"] = kMaxWaitTimeoutMs;
                requestedMs = kMaxWaitTimeoutMs;
            } else if (v > 0) {
                requestedMs = v;
            }
        }
        upstreamTimeoutMs = qMin(requestedMs, kMaxWaitTimeoutMs) + 5000;
    }

    const QString pane = obj.value("pane_id").toString();
    logCommand(login, action, pane);

    const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact) + '\n';

    auto* sock = new QLocalSocket(this);
    auto* timer = new QTimer(sock);
    timer->setSingleShot(true);
    QPointer<HttpConnection> connPtr(conn);
    struct CommandState {
        bool finished = false;
        bool connected = false;
        QByteArray buf;
    };
    auto state = std::make_shared<CommandState>();

    auto finish = [sock, timer, connPtr, cors, state](int status, const QByteArray& body) {
        if (state->finished) return;
        state->finished = true;
        timer->stop();
        sock->abort();
        sock->deleteLater();
        if (connPtr && !connPtr->closed()) connPtr->sendJson(status, body, cors);
    };

    connect(sock, &QLocalSocket::connected, sock, [sock, state, payload] {
        state->connected = true;
        sock->write(payload);
        sock->flush();
    });

    connect(sock, &QLocalSocket::readyRead, sock, [sock, state, finish] {
        state->buf.append(sock->readAll());
        const qsizetype nl = state->buf.indexOf('\n');
        if (nl >= 0) {
            finish(200, state->buf.left(nl));
            return;
        }
        if (state->buf.size() > kMaxUpstreamReplyBytes) {
            finish(502, jsonError(QStringLiteral("Upstream reply too large")));
        }
    });

    connect(sock, &QLocalSocket::disconnected, sock, [state, finish] {
        if (state->finished) return;
        if (!state->buf.trimmed().isEmpty()) {
            finish(200, state->buf.trimmed());
        } else if (!state->connected) {
            finish(503, jsonError(QStringLiteral("Cortland is not running")));
        } else {
            finish(502, jsonError(QStringLiteral("Upstream closed connection")));
        }
    });

    connect(sock, &QLocalSocket::errorOccurred, sock,
            [state, finish](QLocalSocket::LocalSocketError err) {
                if (state->finished) return;
                if (err == QLocalSocket::PeerClosedError && !state->buf.trimmed().isEmpty()) {
                    finish(200, state->buf.trimmed());
                    return;
                }
                if (!state->connected || err == QLocalSocket::ServerNotFoundError ||
                    err == QLocalSocket::ConnectionRefusedError ||
                    err == QLocalSocket::SocketAccessError) {
                    finish(503, jsonError(QStringLiteral("Cortland is not running")));
                } else {
                    finish(502, jsonError(QStringLiteral("Upstream error")));
                }
            });

    connect(timer, &QTimer::timeout, sock,
            [finish] { finish(504, jsonError(QStringLiteral("Upstream request timed out"))); });

    connect(conn, &QObject::destroyed, sock, [sock, timer, state] {
        if (state->finished) return;
        state->finished = true;
        timer->stop();
        sock->abort();
        sock->deleteLater();
    });

    timer->start(upstreamTimeoutMs);
    sock->connectToServer(m_opts.upstreamSocketPath);
}

void ApiServer::handleEvents(HttpConnection* conn, const HttpRequest& req, const HttpHeaderList& cors) {
    if (m_activeStreams >= m_opts.maxEventStreams) {
        conn->sendJson(503, jsonError(QStringLiteral("Too many event streams")), cors);
        return;
    }

    QJsonObject subReq{{"action", "events"}};
    if (!req.query.isEmpty()) {
        const QUrlQuery q(QString::fromUtf8(req.query));
        const QString paneId = q.queryItemValue(QStringLiteral("pane_id"), QUrl::FullyDecoded);
        if (!paneId.isEmpty()) subReq["pane_id"] = paneId;
        const QString type = q.queryItemValue(QStringLiteral("type"), QUrl::FullyDecoded);
        if (!type.isEmpty()) subReq["type"] = type;
    }
    const QByteArray payload = QJsonDocument(subReq).toJson(QJsonDocument::Compact) + '\n';

    ++m_activeStreams;

    auto* sock = new QLocalSocket(this);
    auto* keepalive = new QTimer(sock);
    keepalive->setInterval(m_opts.keepaliveIntervalMs);
    QPointer<HttpConnection> connPtr(conn);
    struct StreamState {
        bool ended = false;
        bool streaming = false;
        QByteArray buf;
    };
    auto state = std::make_shared<StreamState>();

    auto cleanup = [this, sock, keepalive, connPtr, state](bool closeClient) {
        if (state->ended) return;
        state->ended = true;
        keepalive->stop();
        --m_activeStreams;
        sock->abort();
        sock->deleteLater();
        if (closeClient && connPtr && !connPtr->closed()) connPtr->deleteLater();
    };

    connect(sock, &QLocalSocket::connected, sock, [sock, keepalive, connPtr, cors, payload, state, cleanup] {
        if (state->ended || !connPtr || connPtr->closed()) {
            cleanup(false);
            return;
        }
        if (!connPtr->beginSse(cors)) {
            cleanup(false);
            return;
        }
        state->streaming = true;
        sock->write(payload);
        sock->flush();
        if (keepalive->interval() > 0) keepalive->start();
    });

    connect(sock, &QLocalSocket::readyRead, sock, [sock, connPtr, state, cleanup] {
        if (state->ended || !state->streaming) return;
        if (!connPtr || connPtr->closed()) {
            cleanup(false);
            return;
        }
        state->buf.append(sock->readAll());
        qsizetype nl;
        while ((nl = state->buf.indexOf('\n')) >= 0) {
            QByteArray line = state->buf.left(nl);
            state->buf.remove(0, nl + 1);
            if (line.endsWith('\r')) line.chop(1);
            if (line.isEmpty()) continue;
            if (!connPtr->sendSse("data: " + line + "\n\n")) {
                cleanup(false);
                return;
            }
        }
    });

    connect(keepalive, &QTimer::timeout, sock, [connPtr, state, cleanup] {
        if (state->ended || !state->streaming) return;
        if (!connPtr || !connPtr->sendSse(": keepalive\n\n")) cleanup(false);
    });

    connect(sock, &QLocalSocket::errorOccurred, sock,
            [connPtr, cors, state, cleanup](QLocalSocket::LocalSocketError) {
                if (state->ended) return;
                if (!state->streaming && connPtr && !connPtr->closed()) {
                    connPtr->sendJson(503, jsonError(QStringLiteral("Cortland is not running")), cors);
                    cleanup(false);
                    return;
                }
                cleanup(true);
            });

    connect(sock, &QLocalSocket::disconnected, sock, [state, cleanup] {
        if (!state->ended) cleanup(true);
    });

    connect(conn, &HttpConnection::disconnected, sock, [cleanup] { cleanup(false); });
    connect(conn, &QObject::destroyed, sock, [cleanup] { cleanup(false); });

    sock->connectToServer(m_opts.upstreamSocketPath);
}

void ApiServer::logCommand(const QString& login, const QString& action, const QString& pane) {
    const QString dir = QFileInfo(m_opts.logPath).absolutePath();
    if (!QFileInfo::exists(dir)) {
        QDir().mkpath(dir);
        ::chmod(QFile::encodeName(dir).constData(), 0700);
    }
    QFile f(m_opts.logPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) return;
    const QString ts = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    const QString safeLogin = sanitizeLogField(login);
    const QString safeAction = sanitizeLogField(action);
    const QString safePane = pane.isEmpty() ? QStringLiteral("-") : sanitizeLogField(pane);
    const QByteArray line = QStringLiteral("%1 login=%2 action=%3 pane=%4\n")
                                .arg(ts, safeLogin, safeAction, safePane)
                                .toUtf8();
    f.write(line);
}

}  // namespace api
