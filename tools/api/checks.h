#pragma once

#include "http.h"

#include <QByteArray>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

class QProcess;
class QTimer;

namespace api {

struct CheckResult {
    bool allowed = false;
    bool isPreflight = false;  // true for allowed OPTIONS preflight (answer 204 directly)
    int status = 200;
    QByteArray error;
    QString login;             // normalized (trimmed, lowercased) Tailscale-User-Login
    HttpHeaderList corsHeaders;
};

// Pure check logic evaluated before any route.
//
// `apiToken` is this device's API token (readApiToken); empty refuses every
// request. `ownAddresses` are this host's own addresses (every interface,
// Tailscale's included): a request whose X-Forwarded-For names one of them,
// or a loopback address, came from this machine (a sandboxed pane can reach
// the tailnet name too) and is refused, as is one with no X-Forwarded-For.
CheckResult checkRequest(const HttpRequest& req,
                         const QStringList& configuredLogins,
                         const std::optional<QString>& ownerLogin,
                         const QStringList& allowedOrigins,
                         const QByteArray& apiToken,
                         const QList<QHostAddress>& ownAddresses);

// Compares two secrets in time that depends only on their lengths.
bool constantTimeEquals(const QByteArray& a, const QByteArray& b);

// The device token: a secret every request must carry as
// `Authorization: Bearer <token>`. It lives in a mode-0600 file in
// ~/.local/state/cortland/ (made 0700 if new), which no sandboxed pane mounts.
QString defaultApiTokenPath();
// Reads the token, or an empty array if the file is missing, empty, or not a
// private regular file of ours (mode beyond 0600, another owner, a link).
QByteArray readApiToken(const QString& path);
// Reads the token, creating the file with a new random one if there is none.
// Empty if it can't be read or created.
QByteArray ensureApiToken(const QString& path);
// Writes a new random token over the old one; returns it (empty on failure).
QByteArray rotateApiToken(const QString& path);

// Extracts the Self user's LoginName from `tailscale status --json` output.
std::optional<QString> parseTailscaleOwnerLogin(const QByteArray& statusJson);

// Resolves the desktop owner's Tailscale login asynchronously and retries
// every `retryIntervalMs` (default 10 s) until it succeeds.
class OwnerLoginResolver : public QObject {
    Q_OBJECT
public:
    using LookupFn = std::function<void(std::function<void(std::optional<QString>)>)>;

    explicit OwnerLoginResolver(QObject* parent = nullptr);
    ~OwnerLoginResolver() override;

    // Tests inject a fake lookup function.
    void setLookupFn(LookupFn fn) { m_lookupFn = std::move(fn); }
    void setRetryIntervalMs(int ms) { m_retryIntervalMs = ms; }

    void start();
    void stop();
    std::optional<QString> ownerLogin() const { return m_ownerLogin; }

signals:
    void resolved(const QString& login);

private:
    void attempt();
    void onLookupDone(std::optional<QString> login);
    void runTailscaleStatus(std::function<void(std::optional<QString>)> done);

    LookupFn m_lookupFn;
    QTimer* m_retryTimer = nullptr;
    QProcess* m_proc = nullptr;
    int m_retryIntervalMs = 10000;
    bool m_active = false;
    bool m_inFlight = false;
    std::optional<QString> m_ownerLogin;
};

}  // namespace api
