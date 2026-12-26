#include "codexlogin.h"

#include "codexsandbox.h"
#include "privatefiles.h"
#include "shellintegration.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

#include <csignal>
#include <unistd.h>

namespace {

// What's been tried, kept over restarts of cortlandd: how often for the login
// it last tried (known by a digest), and when.
struct Attempts {
    QString login;
    int count = 0;
    qint64 lastAt = 0;
};

QString attemptsPath(const QString& base) { return base + QStringLiteral("/codex-renewal.json"); }

Attempts readAttempts(const QString& base) {
    QFile f(attemptsPath(base));
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    return {o.value(QStringLiteral("login")).toString(), o.value(QStringLiteral("count")).toInt(),
            o.value(QStringLiteral("lastAt")).toInteger()};
}

bool writeAttempts(const QString& base, const Attempts& a) {
    return privatefiles::save(attemptsPath(base),
                              QJsonDocument(QJsonObject{{QStringLiteral("login"), a.login},
                                                        {QStringLiteral("count"), a.count},
                                                        {QStringLiteral("lastAt"), a.lastAt}}).toJson());
}

// The person's own Codex: never Cortland's shim, nor one named by a relative
// path entry, which would be looked for in whatever folder this runs in.
QString findCodex(const QProcessEnvironment& env, const QString& home) {
    QStringList path;
    const QString shims = QDir::cleanPath(shellintegration::shimDirectory());
    for (const QString& dir : env.value(QStringLiteral("PATH")).split(QLatin1Char(':'), Qt::SkipEmptyParts))
        if (dir.startsWith(QLatin1Char('/')) && QDir::cleanPath(dir) != shims) path << dir;
    path << home + QStringLiteral("/.local/bin") << home + QStringLiteral("/.local/share/mise/shims")
         << QStringLiteral("/usr/local/bin") << QStringLiteral("/usr/bin");
    return QStandardPaths::findExecutable(QStringLiteral("codex"), path);
}

QByteArray message(const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n'; }

}  // namespace

CodexLogin::CodexLogin(const QString& base, const QString& home, std::function<bool()> needed,
                       std::function<QProcessEnvironment()> environment, QObject* parent)
    : QObject(parent), m_base(base), m_home(home), m_needed(std::move(needed)), m_environment(std::move(environment)) {
    m_settle.setSingleShot(true);
    m_settle.setInterval(200);
    connect(&m_settle, &QTimer::timeout, this, &CodexLogin::check);
    // Codex replaces the file, so it's the folder that says so.
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] {
        if (!m_settle.isActive()) m_settle.start();
    });
    connect(&m_tick, &QTimer::timeout, this, &CodexLogin::check);
    m_tick.start(m_limits.tickMs);
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this] {
        emit log(QStringLiteral("renewing Codex's login took too long; stopping it"));
        signalAll(SIGTERM);
        QTimer::singleShot(2000, m_codex.get(), [this] { signalAll(SIGKILL); });
    });
    m_settle.start();
}

CodexLogin::~CodexLogin() {
    if (!m_codex) return;
    // It may have the new login and not have saved it: let it end by itself.
    m_codex->disconnect(this);
    m_codex->closeWriteChannel();
    if (m_codex->waitForFinished(10000)) return;
    signalAll(SIGKILL);
    m_codex->waitForFinished(2000);
}

void CodexLogin::setLimits(const Limits& limits) {
    m_limits = limits;
    m_tick.start(m_limits.tickMs);
}

void CodexLogin::watch() {
    const QString codex = m_home + QStringLiteral("/.codex");
    QStringList wanted;
    // The login may be a link: then it's replaced where that leads.
    for (const QString& dir : {QFileInfo(codex).canonicalFilePath(),
                               QFileInfo(QFileInfo(codex + QStringLiteral("/auth.json")).canonicalFilePath()).path()})
        if (dir.startsWith(QLatin1Char('/')) && QFileInfo(dir).isDir() && !wanted.contains(dir)) wanted << dir;
    for (const QString& dir : m_watcher.directories())
        if (!wanted.contains(dir)) m_watcher.removePath(dir);
    for (const QString& dir : std::as_const(wanted))
        if (!m_watcher.directories().contains(dir)) m_watcher.addPath(dir);
}

void CodexLogin::check() {
    watch();
    codexsandbox::syncLogins(m_base, m_home);
    renewIfDue();
}

void CodexLogin::renewIfDue() {
    if (m_codex) return;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const auto due = [&](const QByteArray& login) {
        const auto expires = codexsandbox::loginExpiry(login);
        return expires && *expires - now <= m_limits.aheadSeconds && codexsandbox::loginForSandbox(login);
    };
    if (!due(codexsandbox::savedLogin(m_home)) || !m_needed()) return;

    auto lock = std::make_unique<privatefiles::Lock>(m_base + QStringLiteral("/codex-renewal.lock"), false);
    if (!lock->ok()) return;
    // Another cortlandd, or the person's own Codex, may have done it by now.
    const QByteArray login = codexsandbox::savedLogin(m_home);
    if (!due(login)) return;
    if (QJsonDocument::fromJson(login).object().value(QStringLiteral("tokens")).toObject()
            .value(QStringLiteral("refresh_token")).toString().isEmpty())
        return;

    const QString digest = QString::fromLatin1(QCryptographicHash::hash(login, QCryptographicHash::Sha256).toHex());
    Attempts tried = readAttempts(m_base);
    const int failed = tried.login == digest ? tried.count : 0;
    if (failed >= m_limits.attempts) return;
    const qint64 since = now - tried.lastAt;
    if (since >= 0 && since < m_limits.pauseSeconds * (1 << failed)) return;
    // Noted before it starts: one that never ends well is counted too.
    tried = {digest, failed + 1, now};
    if (!writeAttempts(m_base, tried)) return;

    QProcessEnvironment env = m_environment();
    const QString program = findCodex(env, m_home);
    const QString folder = m_base + QStringLiteral("/codex-renewal");
    if (program.isEmpty() || !privatefiles::makePrivateFolder(folder)) {
        emit log(QStringLiteral("Codex's login needs renewing, but %1")
                     .arg(program.isEmpty() ? QStringLiteral("codex wasn't found") : folder + QStringLiteral(" can't be made")));
        return;
    }
    for (const QString& name : env.keys())
        if (name.startsWith(QLatin1String("CORTLAND_"))) env.remove(name);
    // Any of these would be used in place of the saved login.
    for (const char* name : {"OPENAI_API_KEY", "CODEX_API_KEY", "CODEX_ACCESS_TOKEN"}) env.remove(QLatin1String(name));
    env.insert(QStringLiteral("HOME"), m_home);
    env.insert(QStringLiteral("CODEX_HOME"), m_home + QStringLiteral("/.codex"));
    env.insert(QStringLiteral("PWD"), folder);

    m_lock = std::move(lock);
    m_expiredAt = codexsandbox::loginExpiry(login).value_or(0);
    m_codex = std::make_unique<QProcess>();
    m_codex->setProcessEnvironment(env);
    m_codex->setWorkingDirectory(folder);
    m_codex->setStandardErrorFile(QProcess::nullDevice());
    m_codex->setChildProcessModifier([] { ::setsid(); });  // so all of it can be stopped
    connect(m_codex.get(), &QProcess::started, this, [this] { m_pid = m_codex->processId(); });
    connect(m_codex.get(), &QProcess::readyReadStandardOutput, this, &CodexLogin::readReply);
    connect(m_codex.get(), &QProcess::finished, this, &CodexLogin::finished);
    connect(m_codex.get(), &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) finished();
    }, Qt::QueuedConnection);
    emit log(QStringLiteral("Codex's login is about to expire: having codex renew it (try %1 of %2)")
                 .arg(tried.count).arg(m_limits.attempts));
    m_timeout.start(m_limits.timeoutMs);
    m_codex->start(program, {QStringLiteral("--disable"), QStringLiteral("plugins"), QStringLiteral("--disable"),
                             QStringLiteral("apps"), QStringLiteral("-c"), QStringLiteral("analytics.enabled=false"),
                             QStringLiteral("-c"), QStringLiteral("mcp_servers={}"), QStringLiteral("app-server")});
    m_codex->write(message({{QStringLiteral("id"), 1},
                            {QStringLiteral("method"), QStringLiteral("initialize")},
                            {QStringLiteral("params"),
                             QJsonObject{{QStringLiteral("clientInfo"), QJsonObject{{QStringLiteral("name"), QStringLiteral("cortland")},
                                                                                    {QStringLiteral("version"), QStringLiteral("1")}}}}}}));
}

void CodexLogin::readReply() {
    while (m_codex && m_codex->canReadLine()) {
        const int id = QJsonDocument::fromJson(m_codex->readLine()).object().value(QStringLiteral("id")).toInt();
        if (id == 1) {
            m_codex->write(message({{QStringLiteral("method"), QStringLiteral("initialized")}}));
            m_codex->write(message({{QStringLiteral("id"), 2},
                                    {QStringLiteral("method"), QStringLiteral("account/read")},
                                    {QStringLiteral("params"), QJsonObject{{QStringLiteral("refreshToken"), true}}}}));
        } else if (id == 2) {
            // Whatever it answers: what counts is what it saved. It ends once
            // nothing more can be asked.
            m_codex->closeWriteChannel();
        }
    }
}

void CodexLogin::finished() {
    if (!m_codex) return;
    m_timeout.stop();
    signalAll(SIGKILL);  // anything it left
    m_pid = 0;
    m_codex->disconnect(this);
    m_codex.release()->deleteLater();
    const auto expires = codexsandbox::loginExpiry(codexsandbox::savedLogin(m_home));
    const bool ok = expires && *expires > m_expiredAt;
    m_lock.reset();
    codexsandbox::syncLogins(m_base, m_home);
    emit log(ok ? QStringLiteral("Codex's login was renewed")
                : QStringLiteral("Codex's login wasn't renewed; signing in to Codex outside a sandbox fixes that"));
    emit renewed(ok);
}

void CodexLogin::signalAll(int signal) {
    if (m_pid > 0) ::kill(-pid_t(m_pid), signal);
}
