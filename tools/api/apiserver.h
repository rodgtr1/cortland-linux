#pragma once

#include "checks.h"
#include "http.h"

#include <QObject>
#include <QString>
#include <sys/types.h>

class Config;

namespace api {

struct ServerOptions {
    QString listenSocketPath;    // e.g. $XDG_RUNTIME_DIR/cortland/api.sock
    QString upstreamSocketPath;  // default: $CORTLAND_SOCKET_PATH or ~/.config/cortland/cortland.sock
    QString configPath;          // default: ~/.config/cortland/config.toml
    QString logPath;             // default: ~/.local/state/cortland/api.log
    QString tokenPath;           // default: ~/.local/state/cortland/api-token (defaultApiTokenPath)
    uid_t allowedPeerUid = 0;    // 0 (root) in production; tests pass getuid()
    int maxEventStreams = 16;
    int keepaliveIntervalMs = 20000;
    int requestTimeoutMs = HttpConnection::kDefaultRequestTimeoutMs;
    int ownerRetryIntervalMs = 10000;
    OwnerLoginResolver::LookupFn ownerLookupFn;  // empty = real `tailscale status --json`
    // This host's own addresses, asked on every request (an interface, such
    // as tailscale0, can come up later). Empty = every interface's
    // (QNetworkInterface::allAddresses); tests inject their own.
    std::function<QList<QHostAddress>()> ownAddressesFn;
};

// The cortland-api server: HTTP/1.1 on an AF_UNIX socket, security checks,
// async passthrough to cortland.sock, SSE event streams, health, and logging.
class ApiServer : public QObject {
    Q_OBJECT
public:
    static constexpr int kMaxWaitTimeoutMs = 10 * 60 * 1000;  // 10 minutes
    static constexpr int kDefaultCommandTimeoutMs = 30000;
    static constexpr qsizetype kMaxUpstreamReplyBytes = 16 * 1024 * 1024;

    explicit ApiServer(const ServerOptions& options, QObject* parent = nullptr);
    ~ApiServer() override;

    bool start();
    void stop();
    bool isListening() const;
    QString listenSocketPath() const;
    int activeStreams() const { return m_activeStreams; }
    Config* config() const { return m_config; }
    QString tokenPath() const { return m_opts.tokenPath; }
    OwnerLoginResolver* ownerResolver() const { return m_ownerResolver; }

    static QString defaultUpstreamSocketPath();

private:
    void handleRequest(HttpConnection* conn, const HttpRequest& req);
    void handleHealth(HttpConnection* conn, const HttpHeaderList& cors);
    void handleCommand(HttpConnection* conn, const HttpRequest& req, const QString& login,
                       const HttpHeaderList& cors);
    void handleEvents(HttpConnection* conn, const HttpRequest& req, const HttpHeaderList& cors);
    void logCommand(const QString& login, const QString& action, const QString& pane);

    ServerOptions m_opts;
    Config* m_config = nullptr;
    OwnerLoginResolver* m_ownerResolver = nullptr;
    HttpServer* m_http = nullptr;
    int m_activeStreams = 0;
};

}  // namespace api
