#pragma once

#include "http.h"

#include <QByteArray>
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
CheckResult checkRequest(const HttpRequest& req,
                         const QStringList& configuredLogins,
                         const std::optional<QString>& ownerLogin,
                         const QStringList& allowedOrigins);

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
