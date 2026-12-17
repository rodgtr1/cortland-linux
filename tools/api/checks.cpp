#include "checks.h"

#include "pathutil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRandomGenerator>
#include <QTimer>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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

// The token after "Bearer " (scheme matched case-insensitively), or empty.
QByteArray bearerToken(const QByteArray& authorization) {
    const QByteArray v = authorization.trimmed();
    const qsizetype sp = v.indexOf(' ');
    if (sp <= 0) return {};
    if (v.left(sp).toLower() != "bearer") return {};
    return v.mid(sp + 1).trimmed();
}

// One X-Forwarded-For entry as an address: brackets around IPv6 dropped, an
// IPv4-mapped IPv6 address turned into its IPv4 one, no scope id.
std::optional<QHostAddress> forwardedAddress(QByteArray entry) {
    entry = entry.trimmed();
    if (entry.startsWith('[') && entry.endsWith(']')) entry = entry.mid(1, entry.size() - 2);
    QHostAddress addr;
    if (entry.isEmpty() || !addr.setAddress(QString::fromLatin1(entry))) return std::nullopt;
    return addr;
}

QHostAddress comparable(QHostAddress a) {
    bool ok = false;
    const quint32 v4 = a.toIPv4Address(&ok);
    if (ok) return QHostAddress(v4);
    a.setScopeId(QString());
    return a;
}

// Whether the address is this machine: loopback, unspecified, or one of
// its own interface addresses.
bool isOwnAddress(const QHostAddress& raw, const QList<QHostAddress>& ownAddresses) {
    const QHostAddress addr = comparable(raw);
    if (addr.isLoopback()) return true;
    if (addr == QHostAddress(QHostAddress::AnyIPv4) || addr == QHostAddress(QHostAddress::AnyIPv6)) return true;
    for (const QHostAddress& own : ownAddresses) {
        if (comparable(own) == addr) return true;
    }
    return false;
}

QByteArray newToken() {
    QByteArray raw(32, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32*>(raw.data()), raw.size() / 4);
    return raw.toHex();
}

// Writes `token` to `path` through a private temporary file and a rename,
// so the file is never readable by others, even for a moment, and a link
// at `path` is replaced rather than followed.
bool writeToken(const QString& path, const QByteArray& token) {
    const QString dir = QFileInfo(path).absolutePath();
    if (!QFileInfo::exists(dir)) {
        if (!QDir().mkpath(dir)) return false;
        ::chmod(QFile::encodeName(dir).constData(), 0700);
    }
    QByteArray tmpl = QFile::encodeName(path) + ".XXXXXX";
    const int fd = ::mkostemp(tmpl.data(), O_CLOEXEC);  // mode 0600
    if (fd < 0) return false;
    const QByteArray data = token + '\n';
    bool ok = ::fchmod(fd, 0600) == 0;
    qsizetype off = 0;
    while (ok && off < data.size()) {
        const ssize_t n = ::write(fd, data.constData() + off, size_t(data.size() - off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = false;
        else off += n;
    }
    ok = ok && ::fsync(fd) == 0;
    ::close(fd);
    ok = ok && ::rename(tmpl.constData(), QFile::encodeName(path).constData()) == 0;
    if (!ok) ::unlink(tmpl.constData());
    return ok;
}

}  // namespace

bool constantTimeEquals(const QByteArray& a, const QByteArray& b) {
    // Runs over `b` (the secret) whatever `a` is, so timing gives away
    // neither a matching prefix nor, past its length, anything at all.
    unsigned char diff = a.size() == b.size() ? 0 : 1;
    const qsizetype n = b.size();
    for (qsizetype i = 0; i < n; ++i) {
        const unsigned char x = i < a.size() ? static_cast<unsigned char>(a.at(i)) : 0;
        diff |= x ^ static_cast<unsigned char>(b.at(i));
    }
    return diff == 0;
}

QString defaultApiTokenPath() { return pathutil::stateDir() + QStringLiteral("/api-token"); }

QByteArray readApiToken(const QString& path) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() ||
        (st.st_mode & 077) != 0 || st.st_size > 4096) {
        ::close(fd);
        return {};
    }
    char buf[4097];
    qsizetype len = 0;
    while (len < 4096) {
        const ssize_t n = ::read(fd, buf + len, size_t(4096 - len));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        len += n;
    }
    ::close(fd);
    return QByteArray(buf, len).trimmed();
}

QByteArray ensureApiToken(const QString& path) {
    const QByteArray existing = readApiToken(path);
    if (!existing.isEmpty()) return existing;
    // Missing, or not private (a mode beyond 0600 may have let others read
    // it): a fresh one replaces it.
    return rotateApiToken(path);
}

QByteArray rotateApiToken(const QString& path) {
    const QByteArray token = newToken();
    if (!writeToken(path, token)) return {};
    return readApiToken(path) == token ? token : QByteArray();
}

CheckResult checkRequest(const HttpRequest& req,
                         const QStringList& configuredLogins,
                         const std::optional<QString>& ownerLogin,
                         const QStringList& allowedOrigins,
                         const QByteArray& apiToken,
                         const QList<QHostAddress>& ownAddresses) {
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

    // 2. Where it came from. tailscale serve sets X-Forwarded-For to the
    // client's tailnet address; none means it didn't come through Tailscale,
    // and one of this machine's own (or loopback) means it came from here,
    // perhaps a sandboxed pane reaching the tailnet name. Every entry is
    // checked, so one added by a client can't hide the address Tailscale
    // added after it.
    {
        const QList<QByteArray> entries = req.header("x-forwarded-for").split(',');
        bool any = false;
        for (const QByteArray& e : entries) {
            if (e.trimmed().isEmpty()) continue;
            const std::optional<QHostAddress> addr = forwardedAddress(e);
            if (!addr || isOwnAddress(*addr, ownAddresses)) {
                any = false;
                break;
            }
            any = true;
        }
        if (!any) {
            res.allowed = false;
            res.status = 403;
            res.error = "Forbidden";
            return res;
        }
    }

    // 3. Origin check and CORS headers.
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
            res.corsHeaders.emplaceBack("Access-Control-Allow-Headers", "Authorization, Content-Type");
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

    // 4. The device token (preflights above carry none: browsers never send
    // credentials on one).
    const QByteArray token = bearerToken(req.header("authorization"));
    if (apiToken.isEmpty() || token.isEmpty() || !constantTimeEquals(token, apiToken)) {
        res.allowed = false;
        res.status = 401;
        res.error = "Unauthorized";
        res.corsHeaders.emplaceBack("WWW-Authenticate", "Bearer");
        return res;
    }

    // 5. Content-Type check for POST.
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
