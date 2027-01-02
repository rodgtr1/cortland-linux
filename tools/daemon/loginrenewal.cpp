#include "loginrenewal.h"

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

Attempts readAttempts(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    return {o.value(QStringLiteral("login")).toString(), o.value(QStringLiteral("count")).toInt(),
            o.value(QStringLiteral("lastAt")).toInteger()};
}

bool writeAttempts(const QString& path, const Attempts& a) {
    return privatefiles::save(path,
                              QJsonDocument(QJsonObject{{QStringLiteral("login"), a.login},
                                                        {QStringLiteral("count"), a.count},
                                                        {QStringLiteral("lastAt"), a.lastAt}}).toJson());
}

// The person's own `program`: never Cortland's shim, nor one named by a relative
// path entry, which would be looked for in whatever folder this runs in.
QString findOwn(const QString& program, const QProcessEnvironment& env, const QString& home) {
    QStringList path;
    const QString shims = QDir::cleanPath(shellintegration::shimDirectory());
    for (const QString& dir : env.value(QStringLiteral("PATH")).split(QLatin1Char(':'), Qt::SkipEmptyParts))
        if (dir.startsWith(QLatin1Char('/')) && QDir::cleanPath(dir) != shims) path << dir;
    path << home + QStringLiteral("/.local/bin") << home + QStringLiteral("/.local/share/mise/shims")
         << QStringLiteral("/usr/local/bin") << QStringLiteral("/usr/bin");
    return QStandardPaths::findExecutable(program, path);
}

}  // namespace

LoginRenewal::LoginRenewal(const Agent& agent, const QString& base, const QString& home, std::function<bool()> needed,
                           std::function<QProcessEnvironment()> environment, QObject* parent)
    : QObject(parent), m_agent(agent), m_base(base), m_home(home), m_needed(std::move(needed)), m_environment(std::move(environment)) {
    m_settle.setSingleShot(true);
    m_settle.setInterval(200);
    connect(&m_settle, &QTimer::timeout, this, &LoginRenewal::check);
    // The agent replaces the file, so it's the folder that says so.
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] {
        if (!m_settle.isActive()) m_settle.start();
    });
    connect(&m_tick, &QTimer::timeout, this, &LoginRenewal::check);
    m_tick.start(m_limits.tickMs);
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this] {
        emit log(QStringLiteral("renewing %1's login took too long; stopping it").arg(m_agent.name));
        signalAll(SIGTERM);
        QTimer::singleShot(2000, m_process.get(), [this] { signalAll(SIGKILL); });
    });
    m_settle.start();
}

LoginRenewal::~LoginRenewal() {
    if (!m_process) return;
    // It may have the new login and not have saved it: let it end by itself.
    m_process->disconnect(this);
    m_process->closeWriteChannel();
    if (m_process->waitForFinished(10000)) return;
    signalAll(SIGKILL);
    m_process->waitForFinished(2000);
}

void LoginRenewal::setLimits(const Limits& limits) {
    m_limits = limits;
    m_tick.start(m_limits.tickMs);
}

void LoginRenewal::watch() {
    const QString folder = m_home + m_agent.folder;
    QStringList wanted;
    // The login may be a link: then it's replaced where that leads.
    for (const QString& dir : {QFileInfo(folder).canonicalFilePath(),
                               QFileInfo(QFileInfo(folder + QStringLiteral("/auth.json")).canonicalFilePath()).path()})
        if (dir.startsWith(QLatin1Char('/')) && QFileInfo(dir).isDir() && !wanted.contains(dir)) wanted << dir;
    for (const QString& dir : m_watcher.directories())
        if (!wanted.contains(dir)) m_watcher.removePath(dir);
    for (const QString& dir : std::as_const(wanted))
        if (!m_watcher.directories().contains(dir)) m_watcher.addPath(dir);
}

void LoginRenewal::check() {
    watch();
    syncCopies();
    renewIfDue();
}

void LoginRenewal::renewIfDue() {
    if (m_process) return;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const auto due = [&](const QByteArray& login) {
        const auto expires = expiryOf(login);
        return expires && *expires - now <= m_limits.aheadSeconds && usable(login);
    };
    if (!due(savedLogin()) || !m_needed()) return;

    // Its files: <program>-renewal.lock and .json, and the empty folder.
    const QString folder = m_base + QLatin1Char('/') + m_agent.program + QStringLiteral("-renewal");
    const QString attempts = folder + QStringLiteral(".json");
    auto lock = std::make_unique<privatefiles::Lock>(folder + QStringLiteral(".lock"), false);
    if (!lock->ok()) return;
    // Another cortlandd, or the person's own agent, may have done it by now.
    const QByteArray login = savedLogin();
    if (!due(login)) return;
    if (!renewable(login)) return;

    const QString digest = QString::fromLatin1(QCryptographicHash::hash(login, QCryptographicHash::Sha256).toHex());
    Attempts tried = readAttempts(attempts);
    const int failed = tried.login == digest ? tried.count : 0;
    if (failed >= m_limits.attempts) return;
    const qint64 since = now - tried.lastAt;
    if (since >= 0 && since < m_limits.pauseSeconds * (1 << failed)) return;
    // Noted before it starts: one that never ends well is counted too.
    tried = {digest, failed + 1, now};
    if (!writeAttempts(attempts, tried)) return;

    QProcessEnvironment env = m_environment();
    const QString program = findOwn(m_agent.program, env, m_home);
    if (program.isEmpty() || !privatefiles::makePrivateFolder(folder)) {
        emit log(QStringLiteral("%1's login needs renewing, but %2")
                     .arg(m_agent.name, program.isEmpty() ? m_agent.program + QStringLiteral(" wasn't found")
                                                          : folder + QStringLiteral(" can't be made")));
        return;
    }
    for (const QString& name : env.keys())
        if (name.startsWith(QLatin1String("CORTLAND_"))) env.remove(name);
    env.insert(QStringLiteral("HOME"), m_home);
    env.insert(QStringLiteral("PWD"), folder);
    prepareEnvironment(env);

    m_lock = std::move(lock);
    m_expiredAt = expiryOf(login).value_or(0);
    m_process = std::make_unique<QProcess>();
    m_process->setProcessEnvironment(env);
    m_process->setWorkingDirectory(folder);
    m_process->setStandardErrorFile(QProcess::nullDevice());
    m_process->setChildProcessModifier([] { ::setsid(); });  // so all of it can be stopped
    connect(m_process.get(), &QProcess::started, this, [this] { m_pid = m_process->processId(); });
    connect(m_process.get(), &QProcess::readyReadStandardOutput, this, [this] {
        if (m_process) readReply(*m_process);
    });
    connect(m_process.get(), &QProcess::finished, this, &LoginRenewal::finished);
    connect(m_process.get(), &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) finished();
    }, Qt::QueuedConnection);
    emit log(QStringLiteral("%1's login is about to expire: having %2 renew it (try %3 of %4)")
                 .arg(m_agent.name, m_agent.program)
                 .arg(tried.count).arg(m_limits.attempts));
    m_timeout.start(m_limits.timeoutMs);
    aboutToStart(*m_process);
    m_process->start(program, arguments());
    started(*m_process);
}

void LoginRenewal::finished() {
    if (!m_process) return;
    m_timeout.stop();
    signalAll(SIGKILL);  // anything it left
    m_pid = 0;
    m_process->disconnect(this);
    m_process.release()->deleteLater();
    const auto expires = expiryOf(savedLogin());
    const bool ok = expires && *expires > m_expiredAt;
    m_lock.reset();
    syncCopies();
    emit log(ok ? QStringLiteral("%1's login was renewed").arg(m_agent.name)
                : QStringLiteral("%1's login wasn't renewed; signing in to %1 outside a sandbox fixes that").arg(m_agent.name));
    emit renewed(ok);
}

void LoginRenewal::signalAll(int signal) {
    if (m_pid > 0) ::kill(-pid_t(m_pid), signal);
}
