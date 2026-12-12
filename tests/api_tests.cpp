#include "apiserver.h"
#include "checks.h"
#include "config.h"
#include "http.h"
#include "sandbox.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>
#include <functional>
#include <memory>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace {

struct HttpResponse {
    bool connected = false;
    bool gotData = false;
    int status = 0;
    QHash<QByteArray, QByteArray> headers;  // lowercased
    QByteArray body;
    QByteArray raw;
};

HttpResponse parseHttpResponse(const QByteArray& raw) {
    HttpResponse res;
    res.raw = raw;
    res.gotData = !raw.isEmpty();
    const qsizetype sep = raw.indexOf("\r\n\r\n");
    if (sep < 0) return res;
    const QList<QByteArray> lines = raw.left(sep).split('\n');
    if (lines.isEmpty()) return res;
    QByteArray statusLine = lines.first();
    if (statusLine.endsWith('\r')) statusLine.chop(1);
    const QList<QByteArray> parts = statusLine.split(' ');
    if (parts.size() >= 2) res.status = parts[1].toInt();
    for (int i = 1; i < lines.size(); ++i) {
        QByteArray line = lines[i];
        if (line.endsWith('\r')) line.chop(1);
        const qsizetype colon = line.indexOf(':');
        if (colon > 0) {
            res.headers.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
        }
    }
    res.body = raw.mid(sep + 4);
    return res;
}

HttpResponse sendRawHttp(const QString& socketPath, const QByteArray& rawRequest, int timeoutMs = 5000) {
    QLocalSocket sock;
    sock.connectToServer(socketPath);
    QElapsedTimer t;
    t.start();
    while (sock.state() == QLocalSocket::ConnectingState && t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    HttpResponse res;
    if (sock.state() != QLocalSocket::ConnectedState) return res;
    res.connected = true;

    sock.write(rawRequest);
    sock.flush();

    QByteArray buf;
    while (t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        buf.append(sock.readAll());
        if (sock.state() == QLocalSocket::UnconnectedState) break;
    }
    buf.append(sock.readAll());
    res = parseHttpResponse(buf);
    res.connected = true;
    return res;
}

QByteArray buildRequest(const QByteArray& method,
                        const QByteArray& target,
                        const QList<QPair<QByteArray, QByteArray>>& headers = {},
                        const QByteArray& body = {}) {
    QByteArray out = method + " " + target + " HTTP/1.1\r\nHost: localhost\r\n";
    bool hasCL = false;
    bool hasTE = false;
    for (const auto& h : headers) {
        const QByteArray k = h.first.toLower();
        if (k == "content-length") hasCL = true;
        if (k == "transfer-encoding") hasTE = true;
        out += h.first + ": " + h.second + "\r\n";
    }
    if (!body.isEmpty() && !hasCL && !hasTE) {
        out += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    }
    out += "\r\n";
    out += body;
    return out;
}

// Fake cortland.sock server for testing command passthrough, slow waits, and
// SSE event streams with backlog.
class FakeCortlandServer : public QObject {
    Q_OBJECT
public:
    struct PendingWait {
        QPointer<QLocalSocket> sock;
        QJsonObject req;
    };
    struct Subscriber {
        QPointer<QLocalSocket> sock;
        QString paneId;
        QString type;
    };

    explicit FakeCortlandServer(const QString& path, QObject* parent = nullptr)
        : QObject(parent), m_path(path) {
        QLocalServer::removeServer(path);
        connect(&m_server, &QLocalServer::newConnection, this, &FakeCortlandServer::onConnection);
    }

    ~FakeCortlandServer() override { stop(); }

    bool start() { return m_server.listen(m_path); }
    void stop() {
        for (const auto& s : m_subscribers)
            if (s.sock) s.sock->disconnectFromServer();
        m_subscribers.clear();
        m_server.close();
        QLocalServer::removeServer(m_path);
    }

    void setHoldWaits(bool hold) { m_holdWaits = hold; }
    void setBacklog(const QList<QJsonObject>& events) { m_backlog = events; }

    void releaseWaits(const QJsonObject& reply) {
        const QByteArray line = QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n';
        for (const auto& w : m_pendingWaits) {
            if (w.sock && w.sock->state() == QLocalSocket::ConnectedState) {
                w.sock->write(line);
                w.sock->flush();
                w.sock->disconnectFromServer();
            }
        }
        m_pendingWaits.clear();
    }

    void broadcastEvent(const QJsonObject& ev) {
        const QByteArray line = QJsonDocument(ev).toJson(QJsonDocument::Compact) + '\n';
        for (const auto& s : m_subscribers) {
            if (!s.sock || s.sock->state() != QLocalSocket::ConnectedState) continue;
            if (!s.type.isEmpty() && ev.value("type").toString() != s.type) continue;
            if (!s.paneId.isEmpty() && ev.value("pane_id").toString() != s.paneId) continue;
            s.sock->write(line);
            s.sock->flush();
        }
    }

    QList<QJsonObject> receivedCommands;
    QList<PendingWait> m_pendingWaits;
    QList<Subscriber> m_subscribers;

private:
    void onConnection() {
        while (QLocalSocket* sock = m_server.nextPendingConnection()) {
            auto buf = std::make_shared<QByteArray>();
            auto handled = std::make_shared<bool>(false);
            connect(sock, &QLocalSocket::readyRead, this, [this, sock, buf, handled] {
                if (*handled) return;
                buf->append(sock->readAll());
                const qsizetype nl = buf->indexOf('\n');
                if (nl < 0) return;
                *handled = true;
                const QJsonObject req = QJsonDocument::fromJson(buf->left(nl)).object();
                receivedCommands.append(req);
                const QString action = req.value("action").toString();

                if (action == QLatin1String("events")) {
                    Subscriber sub;
                    sub.sock = sock;
                    sub.paneId = req.value("pane_id").toString();
                    sub.type = req.value("type").toString();
                    m_subscribers.append(sub);
                    const QByteArray hello =
                        QJsonDocument(QJsonObject{{"type", "hello"}, {"at", "2026-01-01T00:00:00.000Z"}})
                            .toJson(QJsonDocument::Compact) +
                        '\n';
                    sock->write(hello);
                    for (const QJsonObject& ev : m_backlog) {
                        if (!sub.type.isEmpty() && ev.value("type").toString() != sub.type) continue;
                        if (!sub.paneId.isEmpty() && ev.value("pane_id").toString() != sub.paneId) continue;
                        sock->write(QJsonDocument(ev).toJson(QJsonDocument::Compact) + '\n');
                    }
                    sock->flush();
                    return;
                }

                if (m_holdWaits && action.startsWith(QLatin1String("wait_"))) {
                    m_pendingWaits.append({sock, req});
                    return;
                }

                const QJsonObject reply{
                    {"ok", true},
                    {"result", QJsonObject{{"echo_action", action}, {"echo_req", req}}},
                };
                sock->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
                sock->flush();
                sock->disconnectFromServer();
            });
            connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
        }
    }

    QString m_path;
    QLocalServer m_server;
    bool m_holdWaits = false;
    QList<QJsonObject> m_backlog;
};

struct TestEnv {
    QTemporaryDir dir{QStringLiteral("/tmp/ca-XXXXXX")};
    QString apiSock;
    QString upstreamSock;
    QString configPath;
    QString logPath;

    TestEnv() {
        apiSock = dir.path() + QStringLiteral("/rt/cortland/api.sock");
        upstreamSock = dir.path() + QStringLiteral("/c.sock");
        configPath = dir.path() + QStringLiteral("/config.toml");
        logPath = dir.path() + QStringLiteral("/state/api.log");
    }

    void writeConfig(const QByteArray& toml) {
        QFile f(configPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(toml);
        f.close();
    }

    api::ServerOptions options(const QString& ownerLogin = QStringLiteral("alice@example.com")) {
        api::ServerOptions opts;
        opts.listenSocketPath = apiSock;
        opts.upstreamSocketPath = upstreamSock;
        opts.configPath = configPath;
        opts.logPath = logPath;
        opts.allowedPeerUid = ::getuid();
        opts.keepaliveIntervalMs = 20000;
        if (!ownerLogin.isEmpty()) {
            opts.ownerLookupFn = [ownerLogin](std::function<void(std::optional<QString>)> done) {
                done(ownerLogin);
            };
        }
        return opts;
    }
};

}  // namespace

class ApiTests : public QObject {
    Q_OBJECT

private slots:
    void nonRootPeerRefused() {
        if (::getuid() == 0) QSKIP("Test requires non-root uid");
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        api::ServerOptions opts = env.options();
        opts.allowedPeerUid = 0;  // override off: production root-only check
        api::ApiServer server(opts);
        QVERIFY(server.start());

        const HttpResponse resp = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "alice@example.com"}}));
        // Server closes immediately with no response bytes.
        QVERIFY(!resp.gotData);
        QCOMPARE(resp.status, 0);
    }

    void missingLoginRefused() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        const HttpResponse resp = sendRawHttp(env.apiSock, buildRequest("GET", "/v1/health"));
        QCOMPARE(resp.status, 403);
    }

    void wrongLoginRefused() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"Alice@Example.COM\"]\n");
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        const HttpResponse bad = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "bob@example.com"}}));
        QCOMPARE(bad.status, 403);

        // Trimmed and case-insensitive match succeeds.
        const HttpResponse ok = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "  alice@example.com  "}}));
        QCOMPARE(ok.status, 200);
    }

    void ownerLookupPendingRefuses() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = []\n");
        int attempts = 0;
        bool ready = false;
        api::ServerOptions opts = env.options(QString());
        opts.ownerRetryIntervalMs = 50;
        opts.ownerLookupFn = [&](std::function<void(std::optional<QString>)> done) {
            ++attempts;
            if (ready) done(QStringLiteral("owner@example.com"));
            else done(std::nullopt);
        };
        api::ApiServer server(opts);
        QVERIFY(server.start());

        // While lookup hasn't succeeded yet, everything is refused.
        const HttpResponse refused = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "owner@example.com"}}));
        QCOMPARE(refused.status, 403);

        // Once retry succeeds, owner is accepted and others still refused.
        ready = true;
        QTRY_VERIFY_WITH_TIMEOUT(server.ownerResolver()->ownerLogin().has_value(), 2000);
        QVERIFY(attempts >= 2);

        const HttpResponse ok = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "OWNER@EXAMPLE.COM"}}));
        QCOMPARE(ok.status, 200);

        const HttpResponse other = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "stranger@example.com"}}));
        QCOMPARE(other.status, 403);
    }

    void badOriginRefused() {
        TestEnv env;
        // Empty allowed_origins: requests without Origin work, any Origin is refused.
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\nallowed_origins = []\n");
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        const HttpResponse noOrigin = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "alice@example.com"}}));
        QCOMPARE(noOrigin.status, 200);

        const HttpResponse anyOrigin = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Origin", "https://evil.example"}}));
        QCOMPARE(anyOrigin.status, 403);

        // With an allowed origin configured, unlisted origins are still refused.
        QVERIFY(server.config()->setStringList("remote", "allowed_origins",
                                               {"https://pwa.tailnet.ts.net"}));
        const HttpResponse badOrigin = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Origin", "https://other.tailnet.ts.net"}}));
        QCOMPARE(badOrigin.status, 403);
    }

    void nullOriginRefused() {
        TestEnv env;
        env.writeConfig(
            "[remote]\nallowed_logins = [\"alice@example.com\"]\nallowed_origins = [\"null\", \"NULL\"]\n");
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        const HttpResponse r1 = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health",
                         {{"Tailscale-User-Login", "alice@example.com"}, {"Origin", "null"}}));
        QCOMPARE(r1.status, 403);

        const HttpResponse r2 = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health",
                         {{"Tailscale-User-Login", "alice@example.com"}, {"Origin", "NULL"}}));
        QCOMPARE(r2.status, 403);
    }

    void contentTypeValidation() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        const QByteArray body = R"({"action":"pane_list"})";

        // application/json; charset=utf-8 accepted.
        const HttpResponse ok = sendRawHttp(
            env.apiSock,
            buildRequest("POST", "/v1/command",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Content-Type", "Application/JSON; charset=utf-8"}},
                         body));
        QCOMPARE(ok.status, 200);

        // Other media types and missing Content-Type -> 415.
        for (const QByteArray& ct :
             {QByteArray("text/plain"), QByteArray("application/x-www-form-urlencoded"), QByteArray()}) {
            QList<QPair<QByteArray, QByteArray>> hdrs{{"Tailscale-User-Login", "alice@example.com"}};
            if (!ct.isEmpty()) hdrs.append({"Content-Type", ct});
            const HttpResponse r = sendRawHttp(env.apiSock, buildRequest("POST", "/v1/command", hdrs, body));
            QCOMPARE(r.status, 415);
        }
    }

    void corsHeadersOnReplies() {
        TestEnv env;
        env.writeConfig(
            "[remote]\nallowed_logins = [\"alice@example.com\"]\n"
            "allowed_origins = [\"https://pwa.tailnet.ts.net\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        // OPTIONS preflight.
        const HttpResponse preflight = sendRawHttp(
            env.apiSock,
            buildRequest("OPTIONS", "/v1/command",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Origin", "https://pwa.tailnet.ts.net"}}));
        QCOMPARE(preflight.status, 204);
        QCOMPARE(preflight.headers.value("access-control-allow-origin"), QByteArray("https://pwa.tailnet.ts.net"));
        QCOMPARE(preflight.headers.value("access-control-allow-methods"), QByteArray("GET, POST"));
        QCOMPARE(preflight.headers.value("access-control-allow-headers"), QByteArray("Content-Type"));
        QCOMPARE(preflight.headers.value("vary"), QByteArray("Origin"));

        // GET reply carries CORS headers.
        const HttpResponse getResp = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Origin", "https://pwa.tailnet.ts.net"}}));
        QCOMPARE(getResp.status, 200);
        QCOMPARE(getResp.headers.value("access-control-allow-origin"), QByteArray("https://pwa.tailnet.ts.net"));
        QCOMPARE(getResp.headers.value("vary"), QByteArray("Origin"));

        // POST reply carries CORS headers.
        const HttpResponse postResp = sendRawHttp(
            env.apiSock,
            buildRequest("POST", "/v1/command",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Origin", "https://pwa.tailnet.ts.net"},
                          {"Content-Type", "application/json"}},
                         R"({"action":"pane_list"})"));
        QCOMPARE(postResp.status, 200);
        QCOMPARE(postResp.headers.value("access-control-allow-origin"), QByteArray("https://pwa.tailnet.ts.net"));
        QCOMPARE(postResp.headers.value("vary"), QByteArray("Origin"));
    }

    void chunkedBodyRead() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        // Split JSON across two chunks.
        const QByteArray c1 = R"({"action":"pane_send_key",)";
        const QByteArray c2 = R"("pane_id":"334","key":"enter"})";
        const QByteArray chunked = QByteArray::number(c1.size(), 16) + "\r\n" + c1 + "\r\n" +
                                   QByteArray::number(c2.size(), 16) + "\r\n" + c2 + "\r\n0\r\n\r\n";

        const HttpResponse resp = sendRawHttp(
            env.apiSock,
            buildRequest("POST", "/v1/command",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Content-Type", "application/json"},
                          {"Transfer-Encoding", "chunked"}},
                         chunked));
        QCOMPARE(resp.status, 200);
        const QJsonObject reply = QJsonDocument::fromJson(resp.body).object();
        QVERIFY(reply.value("ok").toBool());
        QCOMPARE(reply.value("result").toObject().value("echo_action").toString(),
                 QStringLiteral("pane_send_key"));
        QCOMPARE(reply.value("result").toObject().value("echo_req").toObject().value("pane_id").toString(),
                 QStringLiteral("334"));
    }

    void oversizedBodyRefused() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        // Content-Length > 4 MiB refused immediately without sending 4 MiB.
        const HttpResponse cl = sendRawHttp(
            env.apiSock,
            buildRequest("POST", "/v1/command",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Content-Type", "application/json"},
                          {"Content-Length", QByteArray::number(HttpConnection::kMaxBodyBytes + 1)}}));
        QCOMPARE(cl.status, 413);

        // Chunked body declaring a chunk exceeding 4 MiB refused immediately.
        const QByteArray hugeChunk =
            QByteArray::number(HttpConnection::kMaxBodyBytes + 1, 16) + "\r\n";
        const HttpResponse te = sendRawHttp(
            env.apiSock,
            buildRequest("POST", "/v1/command",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Content-Type", "application/json"},
                          {"Transfer-Encoding", "chunked"}},
                         hugeChunk));
        QCOMPARE(te.status, 413);
    }

    void commandPassthroughAndLog() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        const HttpResponse resp = sendRawHttp(
            env.apiSock,
            buildRequest("POST", "/v1/command",
                         {{"Tailscale-User-Login", "Alice@Example.com"},
                          {"Content-Type", "application/json"}},
                         R"({"action":"pane_read","pane_id":"p42","lines":50})"));
        QCOMPARE(resp.status, 200);
        QCOMPARE(resp.headers.value("connection"), QByteArray("close"));
        const QJsonObject reply = QJsonDocument::fromJson(resp.body).object();
        QVERIFY(reply.value("ok").toBool());
        QCOMPARE(reply.value("result").toObject().value("echo_action").toString(),
                 QStringLiteral("pane_read"));
        QCOMPARE(fake.receivedCommands.size(), 1);
        QCOMPARE(fake.receivedCommands.first().value("pane_id").toString(), QStringLiteral("p42"));

        // Command log recorded time, login, action, pane.
        QFile logFile(env.logPath);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        const QString logText = QString::fromUtf8(logFile.readAll());
        QVERIFY(logText.contains(QStringLiteral("login=alice@example.com")));
        QVERIFY(logText.contains(QStringLiteral("action=pane_read")));
        QVERIFY(logText.contains(QStringLiteral("pane=p42")));
    }

    void slowWaitDoesNotBlockSecondRequest() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        fake.setHoldWaits(true);
        QVERIFY(fake.start());
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        // Start a slow wait_output with an oversized timeout (should be capped at 600000 ms).
        QLocalSocket slowSock;
        slowSock.connectToServer(env.apiSock);
        QTRY_COMPARE_WITH_TIMEOUT(slowSock.state(), QLocalSocket::ConnectedState, 2000);
        slowSock.write(buildRequest(
            "POST", "/v1/command",
            {{"Tailscale-User-Login", "alice@example.com"}, {"Content-Type", "application/json"}},
            R"({"action":"wait_output","pane_id":"1","text":"done","timeout_ms":3600000})"));
        slowSock.flush();

        QTRY_COMPARE_WITH_TIMEOUT(fake.m_pendingWaits.size(), 1, 2000);
        // Verify timeout_ms was capped at 10 minutes (600000 ms).
        QCOMPARE(fake.m_pendingWaits.first().req.value("timeout_ms").toInt(), 600000);

        // While wait_output is still pending, a second request completes immediately.
        const HttpResponse fast = sendRawHttp(
            env.apiSock,
            buildRequest("POST", "/v1/command",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Content-Type", "application/json"}},
                         R"({"action":"pane_list"})"));
        QCOMPARE(fast.status, 200);
        QCOMPARE(QJsonDocument::fromJson(fast.body).object().value("result").toObject().value("echo_action").toString(),
                 QStringLiteral("pane_list"));

        // Release the wait and verify the first request completes too.
        fake.releaseWaits(QJsonObject{{"ok", true}, {"result", QJsonObject{{"matched", true}}}});
        QByteArray slowBuf;
        QTRY_VERIFY_WITH_TIMEOUT(
            (slowBuf.append(slowSock.readAll()), slowSock.state() == QLocalSocket::UnconnectedState),
            2000);
        slowBuf.append(slowSock.readAll());
        const HttpResponse slowResp = parseHttpResponse(slowBuf);
        QCOMPARE(slowResp.status, 200);
        QVERIFY(QJsonDocument::fromJson(slowResp.body).object().value("result").toObject().value("matched").toBool());
    }

    void eventsAndShowDiffRefusedOnCommand() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        for (const QByteArray& action : {QByteArray("events"), QByteArray("show_diff")}) {
            const HttpResponse r = sendRawHttp(
                env.apiSock,
                buildRequest("POST", "/v1/command",
                             {{"Tailscale-User-Login", "alice@example.com"},
                              {"Content-Type", "application/json"}},
                             R"({"action":")" + action + R"("})"));
            QCOMPARE(r.status, 400);
        }
        QCOMPARE(fake.receivedCommands.size(), 0);
    }

    void twoStreamsBothGetBacklog() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        fake.setBacklog({
            QJsonObject{{"type", "agent_state"}, {"pane_id", "p1"}, {"state", "working"}},
            QJsonObject{{"type", "agent_state"}, {"pane_id", "p2"}, {"state", "ready"}},
        });
        QVERIFY(fake.start());
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        // Stream 1: unfiltered.
        QLocalSocket s1;
        s1.connectToServer(env.apiSock);
        QTRY_COMPARE_WITH_TIMEOUT(s1.state(), QLocalSocket::ConnectedState, 2000);
        s1.write(buildRequest("GET", "/v1/events", {{"Tailscale-User-Login", "alice@example.com"}}));
        s1.flush();

        // Stream 2: filtered to pane_id=p2&type=agent_state.
        QLocalSocket s2;
        s2.connectToServer(env.apiSock);
        QTRY_COMPARE_WITH_TIMEOUT(s2.state(), QLocalSocket::ConnectedState, 2000);
        s2.write(buildRequest("GET", "/v1/events?pane_id=p2&type=agent_state",
                              {{"Tailscale-User-Login", "alice@example.com"}}));
        s2.flush();

        QByteArray b1, b2;
        QTRY_VERIFY_WITH_TIMEOUT(
            (b1.append(s1.readAll()), b2.append(s2.readAll()),
             b1.contains("\"pane_id\":\"p1\"") && b1.contains("\"pane_id\":\"p2\"") &&
                 b2.contains("\"pane_id\":\"p2\"")),
            2000);
        QVERIFY(b1.contains("text/event-stream"));
        QVERIFY(b1.contains("data: {"));
        QVERIFY(!b2.contains("\"pane_id\":\"p1\""));
        QCOMPARE(server.activeStreams(), 2);

        // Live event arrives on both streams.
        fake.broadcastEvent(QJsonObject{{"type", "agent_state"}, {"pane_id", "p2"}, {"state", "done"}});
        QTRY_VERIFY_WITH_TIMEOUT(
            (b1.append(s1.readAll()), b2.append(s2.readAll()),
             b1.contains("\"state\":\"done\"") && b2.contains("\"state\":\"done\"")),
            2000);

        s1.disconnectFromServer();
        s2.disconnectFromServer();
        QTRY_COMPARE_WITH_TIMEOUT(server.activeStreams(), 0, 2000);
    }

    // GET /v1/events?type=queue: the type goes upstream as the events
    // filter, and a queue event (protocol §4.3) comes out byte for byte.
    void queueEventsForwardedUnchanged() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        QLocalSocket s;
        s.connectToServer(env.apiSock);
        QTRY_COMPARE_WITH_TIMEOUT(s.state(), QLocalSocket::ConnectedState, 2000);
        s.write(buildRequest("GET", "/v1/events?type=queue", {{"Tailscale-User-Login", "alice@example.com"}}));
        s.flush();
        QTRY_COMPARE_WITH_TIMEOUT(fake.m_subscribers.size(), 1, 2000);
        QCOMPARE(fake.receivedCommands.last().value("type").toString(), QStringLiteral("queue"));

        QByteArray b;
        QTRY_VERIFY_WITH_TIMEOUT((b.append(s.readAll()), b.contains("text/event-stream")), 2000);
        const QJsonObject queueEv{
            {"type", "queue"},
            {"root", "/home/u/src/app"},
            {"repo", "app"},
            {"needs", QJsonObject{{"id", "q1a2b"}, {"title", "Parser"}, {"state", "blocked"},
                                  {"kind", "question"}, {"reason", "Which file?"}, {"repo", "app"}}},
            {"at", "2026-12-11T20:00:00Z"}};
        fake.broadcastEvent(QJsonObject{{"type", "agent_state"}, {"pane_id", "p1"}, {"state", "done"}});
        fake.broadcastEvent(queueEv);
        const QByteArray want = "data: " + QJsonDocument(queueEv).toJson(QJsonDocument::Compact) + "\n\n";
        QTRY_VERIFY_WITH_TIMEOUT((b.append(s.readAll()), b.contains(want)), 2000);
        QVERIFY(!b.contains("agent_state"));
        s.disconnectFromServer();
        QTRY_COMPARE_WITH_TIMEOUT(server.activeStreams(), 0, 2000);
    }

    void streamKeepalivesArrive() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        api::ServerOptions opts = env.options();
        opts.keepaliveIntervalMs = 50;
        api::ApiServer server(opts);
        QVERIFY(server.start());

        QLocalSocket s;
        s.connectToServer(env.apiSock);
        QTRY_COMPARE_WITH_TIMEOUT(s.state(), QLocalSocket::ConnectedState, 2000);
        s.write(buildRequest("GET", "/v1/events", {{"Tailscale-User-Login", "alice@example.com"}}));
        s.flush();

        QByteArray buf;
        QTRY_VERIFY_WITH_TIMEOUT((buf.append(s.readAll()), buf.contains(": keepalive\n\n")), 2000);
        s.disconnectFromServer();
    }

    void streamCapEnforced() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        api::ServerOptions opts = env.options();
        opts.maxEventStreams = 16;
        api::ApiServer server(opts);
        QVERIFY(server.start());

        std::vector<std::unique_ptr<QLocalSocket>> streams;
        for (int i = 0; i < 16; ++i) {
            auto s = std::make_unique<QLocalSocket>();
            s->connectToServer(env.apiSock);
            QTRY_COMPARE_WITH_TIMEOUT(s->state(), QLocalSocket::ConnectedState, 2000);
            s->write(buildRequest("GET", "/v1/events", {{"Tailscale-User-Login", "alice@example.com"}}));
            s->flush();
            streams.push_back(std::move(s));
        }
        QTRY_COMPARE_WITH_TIMEOUT(server.activeStreams(), 16, 2000);

        // 17th stream is refused with 503.
        const HttpResponse extra = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/events", {{"Tailscale-User-Login", "alice@example.com"}}));
        QCOMPARE(extra.status, 503);

        for (auto& s : streams) s->disconnectFromServer();
        QTRY_COMPARE_WITH_TIMEOUT(server.activeStreams(), 0, 2000);
    }

    void cortlandNotRunningReturns503() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        // Health reports cortland_running: false.
        const HttpResponse healthOff = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "alice@example.com"}}));
        QCOMPARE(healthOff.status, 200);
        const QJsonObject hOff = QJsonDocument::fromJson(healthOff.body).object();
        QCOMPARE(hOff.value("ok").toBool(), true);
        QCOMPARE(hOff.value("cortland_running").toBool(), false);

        // Command -> 503 with exact error message.
        const HttpResponse cmd = sendRawHttp(
            env.apiSock,
            buildRequest("POST", "/v1/command",
                         {{"Tailscale-User-Login", "alice@example.com"},
                          {"Content-Type", "application/json"}},
                         R"({"action":"pane_list"})"));
        QCOMPARE(cmd.status, 503);
        const QJsonObject cmdObj = QJsonDocument::fromJson(cmd.body).object();
        QCOMPARE(cmdObj.value("ok").toBool(), false);
        QCOMPARE(cmdObj.value("error").toString(), QStringLiteral("Cortland is not running"));

        // Events -> 503 with exact error message.
        const HttpResponse ev = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/events", {{"Tailscale-User-Login", "alice@example.com"}}));
        QCOMPARE(ev.status, 503);
        QCOMPARE(QJsonDocument::fromJson(ev.body).object().value("error").toString(),
                 QStringLiteral("Cortland is not running"));
        QCOMPARE(server.activeStreams(), 0);

        // Once Cortland is running, health reports true.
        FakeCortlandServer fake(env.upstreamSock);
        QVERIFY(fake.start());
        const HttpResponse healthOn = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/health", {{"Tailscale-User-Login", "alice@example.com"}}));
        QCOMPARE(healthOn.status, 200);
        QCOMPARE(QJsonDocument::fromJson(healthOn.body).object().value("cortland_running").toBool(), true);
    }

    void unknownRouteReturns404() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        api::ApiServer server(env.options());
        QVERIFY(server.start());

        const HttpResponse r = sendRawHttp(
            env.apiSock,
            buildRequest("GET", "/v1/does-not-exist", {{"Tailscale-User-Login", "alice@example.com"}}));
        QCOMPARE(r.status, 404);
    }

    void socketPermissionsAndSandboxIsolation() {
        TestEnv env;
        env.writeConfig("[remote]\nallowed_logins = [\"alice@example.com\"]\n");
        const QString home = env.dir.path() + QStringLiteral("/home");
        const QString ws = home + QStringLiteral("/ws");
        QDir().mkpath(ws);
        QDir().mkpath(home + QStringLiteral("/.config/cortland"));

        // Build sandbox args BEFORE Remote / api.sock is started.
        Sandbox::Options so;
        so.homeDir = home;
        so.workspaceRoot = ws;
        so.socketPath = home + QStringLiteral("/.config/cortland/cortland.sock");
        const QStringList args = Sandbox::buildArgs("/bin/sh", {"-c", "true"}, so);
        // Sandbox must not mount api.sock's runtime directory or /run/user.
        const QString runtimeDir = QFileInfo(env.apiSock).absolutePath();
        QVERIFY(!args.join('\n').contains(runtimeDir));
        QVERIFY(!args.join('\n').contains(QStringLiteral("/run/user")));
        QVERIFY(!args.join('\n').contains(QStringLiteral("api.sock")));

        // If bwrap can create user namespaces here, start a sandboxed process
        // BEFORE api.sock is created, then start ApiServer, then verify the
        // already-running sandboxed process cannot see api.sock.
        bool canBwrap = false;
        if (Sandbox::available()) {
            QProcess probe;
            probe.start(Sandbox::bwrapPath(), {"--ro-bind", "/", "/", "--unshare-pid", "--", "/bin/true"});
            probe.waitForFinished(3000);
            canBwrap = (probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0);
        }

        QProcess boxed;
        if (canBwrap) {
            const QString script = QStringLiteral("read line; test -e \"%1\" && echo VISIBLE || echo HIDDEN")
                                       .arg(env.apiSock);
            boxed.start(Sandbox::bwrapPath(), Sandbox::buildArgs("/bin/sh", {"-c", script}, so));
            QVERIFY(boxed.waitForStarted(3000));
        }

        // Now switch Remote on (start ApiServer, creating api.sock).
        {
            api::ApiServer server(env.options());
            QVERIFY(server.start());

            struct stat dirSt{};
            QCOMPARE(::stat(QFile::encodeName(runtimeDir).constData(), &dirSt), 0);
            QCOMPARE(dirSt.st_mode & 0777, mode_t(0700));

            struct stat sockSt{};
            QCOMPARE(::stat(QFile::encodeName(env.apiSock).constData(), &sockSt), 0);
            QCOMPARE(sockSt.st_mode & 0777, mode_t(0600));

            if (canBwrap) {
                boxed.write("go\n");
                boxed.closeWriteChannel();
                QVERIFY(boxed.waitForFinished(3000));
                QCOMPARE(QString::fromUtf8(boxed.readAllStandardOutput()).trimmed(),
                         QStringLiteral("HIDDEN"));
            }
        }

        // Clean shutdown unlinks api.sock.
        QVERIFY(!QFileInfo::exists(env.apiSock));
    }

    void configRemoteDefaultsAndRoundTrip() {
        QVERIFY(Config::defaultText().contains("\n[remote]\n"));
        QVariantMap parsed;
        QString err;
        QVERIFY(Config::parse(Config::defaultText().toUtf8(), parsed, err));
        const QVariantMap remote = parsed.value("remote").toMap();
        QCOMPARE(remote.value("enabled").toBool(), false);
        QVERIFY(remote.value("allowed_logins").toList().isEmpty());
        QVERIFY(remote.value("allowed_origins").toList().isEmpty());

        QTemporaryDir dir(QStringLiteral("/tmp/ca-cfg-XXXXXX"));
        const QString path = dir.path() + QStringLiteral("/config.toml");
        Config cfg(path);
        QVERIFY(!cfg.remoteEnabled());
        QVERIFY(cfg.remoteAllowedLogins().isEmpty());
        QVERIFY(cfg.remoteAllowedOrigins().isEmpty());

        QVERIFY(cfg.setBool("remote", "enabled", true));
        QVERIFY(cfg.setStringList("remote", "allowed_logins", {"alice@example.com"}));
        QVERIFY(cfg.setStringList("remote", "allowed_origins", {"https://pwa.tailnet.ts.net"}));

        Config reloaded(path);
        QVERIFY(reloaded.remoteEnabled());
        QCOMPARE(reloaded.remoteAllowedLogins(), QStringList{"alice@example.com"});
        QCOMPARE(reloaded.remoteAllowedOrigins(), QStringList{"https://pwa.tailnet.ts.net"});
    }

    void parseTailscaleOwnerLoginCases() {
        const QByteArray statusJson = R"({
            "Self": { "ID": "n1", "UserID": 123456789 },
            "User": {
                "123456789": { "ID": 123456789, "LoginName": "Travis@Example.com" }
            }
        })";
        const auto login = api::parseTailscaleOwnerLogin(statusJson);
        QVERIFY(login.has_value());
        QCOMPARE(*login, QStringLiteral("travis@example.com"));

        QVERIFY(!api::parseTailscaleOwnerLogin("not json").has_value());
        QVERIFY(!api::parseTailscaleOwnerLogin("{}").has_value());
    }
};

QTEST_MAIN(ApiTests)
#include "api_tests.moc"
