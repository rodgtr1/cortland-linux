#include "checks.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTimer>

namespace api {

namespace {

QString normalizeLogin(const QString& raw) { return raw.trimmed().toLower(); }

bool isOriginAllowed(const QByteArray& rawOrigin, const QStringList& allowedOrigins, QByteArray& matched) {
    const QString origin = QString::fromUtf8(rawOrigin).trimmed();
    if (origin.isEmpty() || origin.compare(QLatin1String("null"), Qt::CaseInsensitive) == 0) return false;
    for (const QString& candidate : allowedOrigins) {
        const QString c = candidate.trimmed();
        if (c.isEmpty() || c.compare(QLatin1String("null"), Qt::CaseInsensitive) == 0) continue;
        if (c == origin) {
            matched = origin.toUtf8();
            return true;
        }
    }
    return false;
}

bool isJsonMediaType(const QByteArray& rawContentType) {
    QByteArray media = rawContentType;
    const qsizetype semi = media.indexOf(';');
    if (semi >= 0) media = media.left(semi);
    return media.trimmed().toLower() == "application/json";
}

}  // namespace

CheckResult checkRequest(const HttpRequest& req,
                         const QStringList& configuredLogins,
                         const std::optional<QString>& ownerLogin,
                         const QStringList& allowedOrigins) {
    CheckResult res;

    // 1. Login check (Tailscale-User-Login).
    QSet<QString> effectiveLogins;
    if (!configuredLogins.isEmpty()) {
        for (const QString& l : configuredLogins) {
            const QString norm = normalizeLogin(l);
            if (!norm.isEmpty()) effectiveLogins.insert(norm);
        }
    } else if (ownerLogin.has_value()) {
        const QString norm = normalizeLogin(*ownerLogin);
        if (!norm.isEmpty()) effectiveLogins.insert(norm);
    }

    if (effectiveLogins.isEmpty()) {
        // Owner lookup not done yet (or no valid login configured): refuse everything.
        res.allowed = false;
        res.status = 403;
        res.error = "Forbidden";
        return res;
    }

    const QString login = normalizeLogin(QString::fromUtf8(req.header("tailscale-user-login")));
    if (login.isEmpty() || !effectiveLogins.contains(login)) {
        res.allowed = false;
        res.status = 403;
        res.error = "Forbidden";
        return res;
    }
    res.login = login;

    // 2. Origin check and CORS headers.
    if (req.hasHeader("origin")) {
        QByteArray matchedOrigin;
        if (!isOriginAllowed(req.header("origin"), allowedOrigins, matchedOrigin)) {
            res.allowed = false;
            res.status = 403;
            res.error = "Origin not allowed";
            return res;
        }
        res.corsHeaders.emplaceBack("Access-Control-Allow-Origin", matchedOrigin);
        res.corsHeaders.emplaceBack("Vary", "Origin");
        if (req.method == "OPTIONS") {
            res.corsHeaders.emplaceBack("Access-Control-Allow-Methods", "GET, POST");
            res.corsHeaders.emplaceBack("Access-Control-Allow-Headers", "Content-Type");
            res.allowed = true;
            res.isPreflight = true;
            res.status = 204;
            return res;
        }
    } else if (req.method == "OPTIONS") {
        // Preflight without Origin: no CORS headers, still answer 204.
        res.allowed = true;
        res.isPreflight = true;
        res.status = 204;
        return res;
    }

    // 3. Content-Type check for POST.
    if (req.method == "POST") {
        if (!isJsonMediaType(req.header("content-type"))) {
            res.allowed = false;
            res.status = 415;
            res.error = "Content-Type must be application/json";
            return res;
        }
    }

    res.allowed = true;
    res.status = 200;
    return res;
}

std::optional<QString> parseTailscaleOwnerLogin(const QByteArray& statusJson) {
    const QJsonDocument doc = QJsonDocument::fromJson(statusJson);
    if (!doc.isObject()) return std::nullopt;
    const QJsonObject root = doc.object();
    const QJsonObject self = root.value("Self").toObject();
    if (self.isEmpty()) return std::nullopt;

    QString userIdStr;
    const QJsonValue uidVal = self.value("UserID");
    if (uidVal.isDouble()) {
        userIdStr = QString::number(uidVal.toInteger());
    } else if (uidVal.isString()) {
        userIdStr = uidVal.toString();
    }

    if (!userIdStr.isEmpty()) {
        const QJsonObject users = root.value("User").toObject();
        const QJsonObject user = users.value(userIdStr).toObject();
        const QString login = normalizeLogin(user.value("LoginName").toString());
        if (!login.isEmpty()) return login;
    }

    const QString fallback = normalizeLogin(self.value("LoginName").toString());
    if (!fallback.isEmpty()) return fallback;
    return std::nullopt;
}

// --- OwnerLoginResolver ----------------------------------------------------------

OwnerLoginResolver::OwnerLoginResolver(QObject* parent) : QObject(parent) {
    m_retryTimer = new QTimer(this);
    m_retryTimer->setSingleShot(true);
    connect(m_retryTimer, &QTimer::timeout, this, &OwnerLoginResolver::attempt);
}

OwnerLoginResolver::~OwnerLoginResolver() { stop(); }

void OwnerLoginResolver::start() {
    if (m_active) return;
    m_active = true;
    if (!m_ownerLogin.has_value()) attempt();
}

void OwnerLoginResolver::stop() {
    m_active = false;
    m_retryTimer->stop();
    if (m_proc) {
        m_proc->kill();
        m_proc->deleteLater();
        m_proc = nullptr;
    }
    m_inFlight = false;
}

void OwnerLoginResolver::attempt() {
    if (!m_active || m_ownerLogin.has_value() || m_inFlight) return;
    m_inFlight = true;
    auto cb = [this](std::optional<QString> login) { onLookupDone(std::move(login)); };
    if (m_lookupFn) {
        m_lookupFn(std::move(cb));
    } else {
        runTailscaleStatus(std::move(cb));
    }
}

void OwnerLoginResolver::onLookupDone(std::optional<QString> login) {
    m_inFlight = false;
    if (!m_active) return;
    if (login.has_value()) {
        const QString norm = normalizeLogin(*login);
        if (!norm.isEmpty()) {
            m_ownerLogin = norm;
            m_retryTimer->stop();
            emit resolved(norm);
            return;
        }
    }
    m_retryTimer->start(m_retryIntervalMs);
}

void OwnerLoginResolver::runTailscaleStatus(std::function<void(std::optional<QString>)> done) {
    if (m_proc) {
        m_proc->kill();
        m_proc->deleteLater();
        m_proc = nullptr;
    }
    auto* proc = new QProcess(this);
    m_proc = proc;
    auto* timer = new QTimer(proc);
    timer->setSingleShot(true);
    auto finished = std::make_shared<bool>(false);
    auto finish = [this, proc, timer, finished, done = std::move(done)](std::optional<QString> result) {
        if (*finished) return;
        *finished = true;
        timer->stop();
        if (m_proc == proc) m_proc = nullptr;
        proc->deleteLater();
        done(std::move(result));
    };
    connect(timer, &QTimer::timeout, proc, [proc, finish] {
        proc->kill();
        finish(std::nullopt);
    });
    connect(proc, &QProcess::errorOccurred, proc, [finish](QProcess::ProcessError) {
        finish(std::nullopt);
    });
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), proc,
            [proc, finish](int code, QProcess::ExitStatus status) {
                if (status != QProcess::NormalExit || code != 0) {
                    finish(std::nullopt);
                    return;
                }
                finish(parseTailscaleOwnerLogin(proc->readAllStandardOutput()));
            });
    timer->start(5000);
    proc->start(QStringLiteral("tailscale"), {QStringLiteral("status"), QStringLiteral("--json")});
}

}  // namespace api
