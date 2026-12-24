#include "proofsite.h"

#include "outputfile.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace proofsite {

namespace {

// The process's start time (field 22 of /proc/<pid>/stat), or empty when
// it isn't running.
QByteArray startTime(qint64 pid) {
    QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QByteArray stat = f.readAll();
    const qsizetype close = stat.lastIndexOf(')');
    if (close < 0) return {};
    const QList<QByteArray> fields = stat.mid(close + 2).split(' ');
    // Fields from the third ("state") on: start time is the 22nd overall.
    return fields.size() > 19 ? fields[19] : QByteArray();
}

}  // namespace

// --- the browser -------------------------------------------------------------------

const QStringList& browserNames() {
    static const QStringList names = {
        QStringLiteral("google-chrome-stable"), QStringLiteral("google-chrome"),
        QStringLiteral("chromium"),             QStringLiteral("chromium-browser"),
        QStringLiteral("brave"),                QStringLiteral("brave-browser"),
        QStringLiteral("brave-browser-stable"), QStringLiteral("microsoft-edge-stable"),
        QStringLiteral("microsoft-edge"),
    };
    return names;
}

QString findBrowser(const QProcessEnvironment& env) {
    const QStringList path = env.value(QStringLiteral("PATH")).split(QLatin1Char(':'), Qt::SkipEmptyParts);
    if (env.contains(QStringLiteral("CORTLAND_PROOF_BROWSER"))) {
        const QString given = env.value(QStringLiteral("CORTLAND_PROOF_BROWSER")).trimmed();
        if (given.isEmpty() || given == QLatin1String("none")) return {};
        if (given.contains(QLatin1Char('/'))) {
            const QFileInfo f(given);
            return f.isFile() && f.isExecutable() ? f.absoluteFilePath() : QString();
        }
        return QStandardPaths::findExecutable(given, path);
    }
    for (const QString& name : browserNames())
        if (const QString found = QStandardPaths::findExecutable(name, path); !found.isEmpty()) return found;
    return {};
}

QUrl siteUrl(const QUrl& base, const QString& path) {
    const QUrl rel(path.isEmpty() ? QStringLiteral("/") : path);
    if (!rel.isValid() || !rel.scheme().isEmpty() || !rel.host().isEmpty()) return {};
    const QUrl out = base.resolved(rel);
    if (out.scheme() != base.scheme() || out.host() != base.host() || out.port() != base.port()) return {};
    return out;
}

// --- processes ---------------------------------------------------------------------

QString registryDirectory() {
    QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtime.isEmpty() || !QDir::isAbsolutePath(runtime))
        return QStringLiteral("/tmp/cortland-%1/proof-procs").arg(::getuid());
    return QDir::cleanPath(runtime + QStringLiteral("/cortland/proof-procs"));
}

int sweepOrphans(const QString& dir, const QString& profiles) {
    int killed = 0;
    const QDir d(dir);
    for (const QString& name : d.entryList(QDir::Files)) {
        bool ok = false;
        const qint64 pgid = name.toLongLong(&ok);
        QFile f(d.filePath(name));
        if (!ok || pgid <= 1 || !f.open(QIODevice::ReadOnly)) continue;
        const QList<QByteArray> words = f.readAll().simplified().split(' ');
        f.close();
        if (words.size() < 3) {
            QFile::remove(d.filePath(name));
            continue;
        }
        const qint64 owner = words[0].toLongLong();
        // Its Cortland is still running: the group is still wanted.
        if (owner > 0 && startTime(owner) == words[1]) continue;
        const QByteArray leader = startTime(pgid);
        // The leader's id went to some other process: the group is long gone
        // (an id isn't handed out while a group has it).
        const bool reused = !leader.isEmpty() && leader != words[2];
        if (!reused && ::kill(-pid_t(pgid), SIGKILL) == 0) ++killed;
        QFile::remove(d.filePath(name));
    }
    // Browser profiles: "cortland-browser-<pid>-<start time>-<random>", or
    // "cortland-browser-<pid>-<ms>" from before start times were in the name.
    const QDir p(profiles);
    for (const QFileInfo& f : p.entryInfoList({QStringLiteral("cortland-browser-*")},
                                              QDir::Dirs | QDir::NoSymLinks | QDir::NoDotAndDotDot | QDir::Hidden)) {
        if (f.isSymLink() || f.ownerId() != ::getuid()) continue;
        const QStringList words = f.fileName().split(QLatin1Char('-'));
        bool ok = false;
        const qint64 owner = words.value(2).toLongLong(&ok);
        if (!ok || owner <= 0) continue;
        const QByteArray running = startTime(owner);
        // Its Cortland is still running (for the old names: something with its id is).
        const bool wanted = words.size() >= 5 ? running == words[3].toLatin1() : !running.isEmpty();
        if (!wanted) QDir(f.absoluteFilePath()).removeRecursively();
    }
    return killed;
}

QString profilePrefix() {
    return QStringLiteral("cortland-browser-%1-%2-")
        .arg(::getpid())
        .arg(QString::fromLatin1(startTime(::getpid())));
}

Group::Group(QObject* parent) : QObject(parent) {}

Group::~Group() {
    if (m_pgid > 0) ::kill(-pid_t(m_pgid), SIGKILL);
    if (m_process) {
        QObject::disconnect(m_process, nullptr, this, nullptr);
        if (m_process->state() != QProcess::NotRunning) {
            m_process->kill();
            m_process->waitForFinished(2000);
        }
    }
    forget();
}

void Group::start(const QString& program, const QStringList& args, const QString& workDir,
                  const QProcessEnvironment& env, std::function<void()> setup, const QString& registry) {
    auto* p = new QProcess(this);
    m_process = p;
    p->setWorkingDirectory(workDir);
    p->setProcessChannelMode(QProcess::MergedChannels);
    p->setStandardInputFile(QProcess::nullDevice());
    p->setProcessEnvironment(env);
    p->setChildProcessModifier([setup] {
        // Its own group, killed whole; and it dies with Cortland.
        ::setpgid(0, 0);
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (setup) setup();
    });
    connect(p, &QProcess::readyRead, this, [this, p] {
        take(p->readAll());
    });
    connect(p, &QProcess::started, this, [this, p, registry] {
        m_pgid = p->processId();
        if (m_stopping) {
            // stop() came before it had started: nothing is kept, and it doesn't run.
            if (m_pgid > 0) ::kill(-pid_t(m_pgid), SIGKILL);
            p->kill();
            m_pgid = 0;
            return;
        }
        if (!registry.isEmpty() && m_pgid > 0 && QDir().mkpath(registry)) {
            QFile::setPermissions(registry, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
            m_record = QDir(registry).filePath(QString::number(m_pgid));
            QSaveFile f(m_record);
            if (f.open(QIODevice::WriteOnly)) {
                f.write(QByteArray::number(qint64(::getpid())) + ' ' + startTime(::getpid()) + ' ' +
                        startTime(m_pgid) + '\n');
                if (!f.commit()) m_record.clear();
            } else {
                m_record.clear();
            }
        }
        emit started();
    });
    connect(p, &QProcess::finished, this, [this, p](int code, QProcess::ExitStatus status) {
        take(p->readAll());
        // Whatever it left behind in its group goes with it.
        if (m_pgid > 0) ::kill(-pid_t(m_pgid), SIGKILL);
        if (m_stopping) return;
        forget();
        emit exited(status == QProcess::NormalExit ? code : -1, QString());
    });
    connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart || m_stopping) return;
        emit exited(-1, p->errorString());
    });
    p->start(program, args);
}

void Group::take(const QByteArray& more) {
    if (printed) printed(more);
    m_output += more;
    if (m_output.size() > 64 * 1024) m_output = m_output.right(64 * 1024);
}

void Group::stop() {
    if (m_stopping) return;
    m_stopping = true;
    if (m_pgid <= 0) {
        // Not started yet: started kills its group once it has one.
        if (m_process) m_process->kill();
        return;
    }
    // A moment to stop cleanly, then everything in the group is killed.
    ::kill(-pid_t(m_pgid), SIGTERM);
    QTimer::singleShot(1500, this, [this] {
        if (m_pgid > 0) ::kill(-pid_t(m_pgid), SIGKILL);
        if (m_process && m_process->state() != QProcess::NotRunning) m_process->kill();
        forget();
    });
}

void Group::forget() {
    if (!m_record.isEmpty()) QFile::remove(m_record);
    m_record.clear();
    m_pgid = 0;
}

QString Group::outputTail(int lines) const {
    QStringList all = QString::fromUtf8(m_output).split(QLatin1Char('\n'));
    while (!all.isEmpty() && all.last().trimmed().isEmpty()) all.removeLast();
    return all.mid(std::max<qsizetype>(0, all.size() - lines)).join(QLatin1Char('\n')).trimmed();
}

// --- waiting for the site ----------------------------------------------------------

ReadyWait::ReadyWait(QObject* parent) : QObject(parent) {
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, &ReadyWait::attempt);
}

ReadyWait::~ReadyWait() { stop(); }

void ReadyWait::start(const QUrl& url, int timeoutMs, int intervalMs) {
    stop();
    if (!m_net) {
        m_net = new QNetworkAccessManager(this);
        m_net->setProxy(QNetworkProxy::NoProxy);
    }
    m_url = url;
    m_timeoutMs = std::max(0, timeoutMs);
    m_intervalMs = std::max(10, intervalMs);
    m_lastError.clear();
    m_active = true;
    m_clock.start();
    attempt();
}

void ReadyWait::stop() {
    m_active = false;
    m_retry.stop();
    if (QNetworkReply* r = m_reply) {
        m_reply = nullptr;
        QObject::disconnect(r, nullptr, this, nullptr);
        r->abort();
        r->deleteLater();
    }
}

void ReadyWait::attempt() {
    if (!m_active) return;
    QNetworkRequest req(m_url);
    const qint64 left = m_timeoutMs - m_clock.elapsed();
    req.setTransferTimeout(int(std::clamp<qint64>(left, 1000, 3000)));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    QNetworkReply* reply = m_net->get(req);
    m_reply = reply;
    connect(reply, &QNetworkReply::sslErrors, reply, [reply] { reply->ignoreSslErrors(); });
    auto answered = [this, reply] {
        const QVariant status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        if (!status.isValid() || reply != m_reply) return false;
        m_reply = nullptr;
        m_active = false;
        QObject::disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
        emit this->answered(status.toInt());
        return true;
    };
    connect(reply, &QNetworkReply::metaDataChanged, this, [answered] { answered(); });
    connect(reply, &QNetworkReply::finished, this, [this, reply, answered] {
        if (reply != m_reply) return;
        if (answered()) return;
        m_lastError = reply->errorString();
        m_reply = nullptr;
        reply->deleteLater();
        if (m_clock.elapsed() + m_intervalMs < m_timeoutMs) {
            m_retry.start(m_intervalMs);
            return;
        }
        m_active = false;
        emit timedOut(m_lastError);
    });
}

// --- the server --------------------------------------------------------------------

Server::Server(QObject* parent) : QObject(parent) {}

Server::~Server() = default;

void Server::start(const ServeOptions& options) {
    m_options = options;
    m_wait = std::make_unique<ReadyWait>();
    // Something answering already is some other site: screenshots of it
    // would prove nothing.
    connect(m_wait.get(), &ReadyWait::answered, this, [this] {
        fail(tr("something already answers at %1, so Cortland didn't start this checkout's site there. Stop it, "
                "or set another [proof] url.")
                 .arg(m_options.url.toString()));
    });
    connect(m_wait.get(), &ReadyWait::timedOut, this, [this] { QTimer::singleShot(0, this, &Server::launch); });
    m_wait->start(m_options.url, 0);
}

void Server::launch() {
    if (m_done) return;
    m_wait->disconnect(this);
    m_group = std::make_unique<Group>();
    connect(m_group.get(), &Group::exited, this, [this](int code, const QString& error) {
        const QString tail = m_group->outputTail();
        QString why = !error.isEmpty() ? tr("its command couldn't start: %1").arg(error)
                      : code >= 0     ? tr("its command ended (exit %1)").arg(code)
                                      : tr("its command was killed");
        if (!tail.isEmpty()) why += QStringLiteral(":\n") + tail;
        if (!m_ready) {
            fail(why);
            return;
        }
        m_ready = false;
        m_done = true;
        emit ended(why);
    });
    connect(m_wait.get(), &ReadyWait::answered, this, [this] {
        if (m_done) return;
        m_ready = true;
        emit ready();
    });
    connect(m_wait.get(), &ReadyWait::timedOut, this, [this](const QString& last) {
        QString why = tr("%1 didn't answer within %n s", nullptr, m_options.readyTimeoutSeconds).arg(m_options.url.toString());
        if (!last.isEmpty()) why += QStringLiteral(" (") + last + QLatin1Char(')');
        if (const QString tail = m_group ? m_group->outputTail() : QString(); !tail.isEmpty())
            why += QStringLiteral(":\n") + tail;
        fail(why);
    });
    if (!m_options.log.isEmpty())
        m_group->printed = [log = std::make_shared<OutputFile>(m_options.log)](const QByteArray& more) { log->write(more); };
    m_group->start(m_options.program, m_options.args, m_options.workDir, m_options.env, {}, m_options.registry);
    m_wait->start(m_options.url, m_options.readyTimeoutSeconds * 1000);
}

void Server::fail(const QString& why) {
    if (m_done) return;
    m_done = true;
    stop();
    emit failed(why);
}

void Server::stop() {
    m_done = true;
    m_ready = false;
    if (m_wait) m_wait->stop();
    if (m_group) {
        m_group->disconnect(this);
        m_group->stop();
    }
}

// --- the browser, over the DevTools protocol -----------------------------------------

Browser::Browser(QObject* parent) : QObject(parent) {
    m_startTimer.setSingleShot(true);
    connect(&m_startTimer, &QTimer::timeout, this, [this] { fail(tr("it didn't start within 30 s")); });
}

Browser::~Browser() {
    m_done = true;
    closePipes();
}

void Browser::closePipes() {
    for (QSocketNotifier** n : {&m_notifier, &m_writeNotifier}) {
        if (!*n) continue;
        (*n)->setEnabled(false);
        (*n)->deleteLater();
        *n = nullptr;
    }
    m_outbox.clear();
    m_outSent = 0;
    for (int* fd : {&m_toBrowser, &m_childIn}) {
        if (*fd >= 0) ::close(*fd);
        *fd = -1;
    }
    m_fromBrowser = -1;  // the same socket as m_toBrowser
    m_childOut = -1;
}

void Browser::start(const QString& path, const QString& profileDir, const QProcessEnvironment& env, int width,
                    int height, const QString& registry) {
    // One socket pair: the browser reads commands from fd 3 and writes
    // replies to fd 4, both its end here.
    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        QTimer::singleShot(0, this, [this] { fail(tr("no socket for it: %1").arg(QString::fromLocal8Bit(::strerror(errno)))); });
        return;
    }
    m_toBrowser = m_fromBrowser = sv[0];
    m_childIn = m_childOut = sv[1];
    ::fcntl(m_fromBrowser, F_SETFL, ::fcntl(m_fromBrowser, F_GETFL) | O_NONBLOCK);
    m_notifier = new QSocketNotifier(m_fromBrowser, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &Browser::readMore);

    const QStringList args = {
        QStringLiteral("--headless=new"),
        QStringLiteral("--remote-debugging-pipe"),
        QStringLiteral("--user-data-dir=") + profileDir,
        QStringLiteral("--no-first-run"),
        QStringLiteral("--no-default-browser-check"),
        QStringLiteral("--disable-extensions"),
        QStringLiteral("--disable-background-networking"),
        QStringLiteral("--disable-component-update"),
        QStringLiteral("--disable-default-apps"),
        QStringLiteral("--disable-sync"),
        QStringLiteral("--disable-features=Translate,MediaRouter,OptimizationHints"),
        QStringLiteral("--password-store=basic"),
        QStringLiteral("--use-mock-keychain"),
        QStringLiteral("--mute-audio"),
        QStringLiteral("--hide-scrollbars"),
        QStringLiteral("--window-size=%1,%2").arg(width).arg(height),
        QStringLiteral("about:blank"),
    };
    m_group = std::make_unique<Group>();
    connect(m_group.get(), &Group::exited, this, [this](int code, const QString& error) {
        const QString tail = m_group->outputTail(6);
        QString why = !error.isEmpty() ? error : tr("it exited (%1)").arg(code);
        if (!tail.isEmpty()) why += QStringLiteral(":\n") + tail;
        fail(why);
    });
    connect(m_group.get(), &Group::started, this, [this, width, height] {
        // Its end of the socket is its own now.
        if (m_childIn >= 0) ::close(m_childIn);
        m_childIn = m_childOut = -1;
        // A page of its own, attached with a session.
        send(QStringLiteral("Target.createTarget"), {{QStringLiteral("url"), QStringLiteral("about:blank")}}, {},
             [this, width, height](const QJsonObject& r, const QString& error) {
                 if (!error.isEmpty()) return fail(error);
                 send(QStringLiteral("Target.attachToTarget"),
                      {{QStringLiteral("targetId"), r.value(QStringLiteral("targetId")).toString()},
                       {QStringLiteral("flatten"), true}},
                      {}, [this, width, height](const QJsonObject& r, const QString& error) {
                          if (!error.isEmpty()) return fail(error);
                          m_session = r.value(QStringLiteral("sessionId")).toString();
                          call(QStringLiteral("Page.enable"), {}, [](const QJsonObject&, const QString&) {});
                          call(QStringLiteral("Runtime.enable"), {}, [](const QJsonObject&, const QString&) {});
                          call(QStringLiteral("Emulation.setDeviceMetricsOverride"),
                               {{QStringLiteral("width"), width},
                                {QStringLiteral("height"), height},
                                {QStringLiteral("deviceScaleFactor"), 1},
                                {QStringLiteral("mobile"), false}},
                               [this](const QJsonObject&, const QString& error) {
                                   if (!error.isEmpty()) return fail(error);
                                   m_startTimer.stop();
                                   m_ready = true;
                                   emit ready();
                               });
                      });
             });
    });
    const int child = m_childIn;
    m_startTimer.start(30000);
    m_group->start(path, args, profileDir, env,
                   [child] {
                       // Above the low numbers, then onto 3 and 4 (dup2
                       // clears close-on-exec there).
                       const int moved = ::fcntl(child, F_DUPFD_CLOEXEC, 10);
                       ::dup2(moved, 3);
                       ::dup2(moved, 4);
                   },
                   registry);
}

void Browser::stop() {
    m_done = true;
    m_startTimer.stop();
    m_pending.clear();
    closePipes();
    if (m_group) {
        m_group->disconnect(this);
        m_group->stop();
    }
}

void Browser::fail(const QString& why) {
    if (m_done) return;
    m_done = true;
    m_startTimer.stop();
    const auto pending = std::exchange(m_pending, {});
    closePipes();
    if (m_group) {
        m_group->disconnect(this);
        m_group->stop();
    }
    // Said first, so what's running ends with this error; then whoever waits
    // for a reply hears it won't come.
    QPointer<Browser> self(this);
    emit failed(why);
    if (!self) return;
    for (const Reply& r : pending)
        if (r) r({}, why);
}

void Browser::call(const QString& method, const QJsonObject& params, Reply reply) {
    send(method, params, m_session, std::move(reply));
}

void Browser::send(const QString& method, const QJsonObject& params, const QString& session, Reply reply) {
    if (m_done || m_toBrowser < 0) {
        if (reply) QTimer::singleShot(0, this, [reply] { reply({}, tr("the browser has stopped")); });
        return;
    }
    const int id = m_nextId++;
    QJsonObject msg{{QStringLiteral("id"), id}, {QStringLiteral("method"), method}, {QStringLiteral("params"), params}};
    if (!session.isEmpty()) msg[QStringLiteral("sessionId")] = session;
    QByteArray data = QJsonDocument(msg).toJson(QJsonDocument::Compact);
    data.append('\0');
    m_pending.insert(id, std::move(reply));
    // After whatever is still waiting to go, in order.
    m_outbox.append(data);
    flush();
}

void Browser::flush() {
    if (m_done || m_toBrowser < 0) return;
    while (m_outSent < m_outbox.size()) {
        const ssize_t n = ::send(m_toBrowser, m_outbox.constData() + m_outSent, size_t(m_outbox.size() - m_outSent),
                                 MSG_NOSIGNAL);
        if (n > 0) {
            m_outSent += n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // Its side is full: the rest goes once it has read some.
            if (!m_writeNotifier) {
                m_writeNotifier = new QSocketNotifier(m_toBrowser, QSocketNotifier::Write, this);
                connect(m_writeNotifier, &QSocketNotifier::activated, this, &Browser::flush);
            }
            m_writeNotifier->setEnabled(true);
            return;
        } else {
            m_outbox.clear();
            m_outSent = 0;
            QTimer::singleShot(0, this, [this] { fail(tr("its pipe closed")); });
            return;
        }
    }
    m_outbox.clear();
    m_outSent = 0;
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
}

void Browser::evaluate(const QString& expression, std::function<void(const QJsonValue&, const QString&)> done) {
    call(QStringLiteral("Runtime.evaluate"),
         {{QStringLiteral("expression"), expression},
          {QStringLiteral("returnByValue"), true},
          {QStringLiteral("awaitPromise"), true}},
         [done](const QJsonObject& r, const QString& error) {
             if (!error.isEmpty()) return done({}, error);
             const QJsonObject ex = r.value(QStringLiteral("exceptionDetails")).toObject();
             if (!ex.isEmpty()) {
                 QString text = ex.value(QStringLiteral("exception")).toObject().value(QStringLiteral("description")).toString();
                 if (text.isEmpty()) text = ex.value(QStringLiteral("text")).toString();
                 return done({}, text.section(QLatin1Char('\n'), 0, 0));
             }
             done(r.value(QStringLiteral("result")).toObject().value(QStringLiteral("value")), {});
         });
}

void Browser::readMore() {
    if (m_fromBrowser < 0) return;
    char chunk[65536];
    for (;;) {
        const ssize_t n = ::read(m_fromBrowser, chunk, sizeof chunk);
        if (n > 0) {
            m_buffer.append(chunk, n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        // Closed.
        QTimer::singleShot(0, this, [this] { fail(tr("it closed its pipe")); });
        break;
    }
    QPointer<Browser> self(this);
    qsizetype end;
    while (self && !m_done && (end = m_buffer.indexOf('\0')) >= 0) {
        const QByteArray message = m_buffer.left(end);
        m_buffer.remove(0, end + 1);
        received(message);
    }
}

void Browser::received(const QByteArray& message) {
    const QJsonObject o = QJsonDocument::fromJson(message).object();
    if (o.contains(QStringLiteral("id"))) {
        const Reply reply = m_pending.take(o.value(QStringLiteral("id")).toInt());
        if (!reply) return;
        const QJsonObject error = o.value(QStringLiteral("error")).toObject();
        if (!error.isEmpty()) reply({}, error.value(QStringLiteral("message")).toString());
        else reply(o.value(QStringLiteral("result")).toObject(), {});
        return;
    }
    const QString method = o.value(QStringLiteral("method")).toString();
    const QJsonObject params = o.value(QStringLiteral("params")).toObject();
    if (method == QLatin1String("Target.detachedFromTarget") &&
        params.value(QStringLiteral("sessionId")).toString() == m_session && !m_session.isEmpty()) {
        fail(tr("its page closed"));
        return;
    }
    if (method == QLatin1String("Inspector.targetCrashed")) {
        fail(tr("its page crashed"));
        return;
    }
    if (!m_session.isEmpty() && o.value(QStringLiteral("sessionId")).toString() == m_session) emit pageEvent(method, params);
}

// --- running the steps ---------------------------------------------------------------

namespace {

// Finds the first visible match of a selector ("text=…" or CSS). `mode`:
// 0 just finds, 1 scrolls it into view, 2 also focuses it. Returns
// {found, x, y} (its centre) or {error}.
QString findScript(const QString& selector, int mode) {
    const QByteArray quoted = QJsonDocument(QJsonArray{selector}).toJson(QJsonDocument::Compact);
    return QStringLiteral(R"JS((function(sel, mode) {
  // Shown: a box, and neither it nor an ancestor hidden, undisplayed or
  // fully transparent (a toast inside an opacity:0 wrapper isn't shown).
  const shown = e => !!e.checkVisibility &&
    e.checkVisibility({opacityProperty: true, visibilityProperty: true, contentVisibilityAuto: true});
  function visible(e) {
    if (!e.getBoundingClientRect) return false;
    const r = e.getBoundingClientRect();
    if (r.width <= 0 || r.height <= 0) return false;
    return shown(e);
  }
  const norm = s => (s || '').replace(/\s+/g, ' ').trim();
  // An element's text without its hidden parts: innerText keeps a
  // transparent child's text, so a shown parent would "show" it.
  // A select shows only its chosen options' labels, never the rest.
  function shownText(e) {
    if (e.tagName === 'SELECT')
      return Array.from(e.selectedOptions || []).map(o => o.label || o.text).join(', ');
    let out = '';
    for (const n of e.childNodes) {
      if (n.nodeType === Node.TEXT_NODE) out += n.data;
      else if (n.nodeType === Node.ELEMENT_NODE) {
        if (!shown(n)) continue;
        if (n.tagName === 'BR') { out += ' '; continue; }
        const inline = getComputedStyle(n).display.startsWith('inline');
        out += inline ? shownText(n) : ' ' + shownText(n) + ' ';
      }
    }
    return out;
  }
  let el = null;
  if (sel.startsWith('text=')) {
    let t = norm(sel.slice(5));
    if (t.length > 1 && /^(".*"|'.*')$/.test(t)) t = norm(t.slice(1, -1));
    // Nothing to find: every element "includes" "" (parseSteps refuses it).
    if (!t) return {error: 'an empty "text=", with no text to find'};
    const textOf = e => norm(e.tagName === 'INPUT' && /^(button|submit|reset)$/i.test(e.type) ? e.value : shownText(e));
    // A select's options are found through the select, by its chosen labels.
    const all = Array.from(document.querySelectorAll('body, body *'))
      .filter(e => visible(e) && !(e.parentElement && e.parentElement.closest('select')));
    let c = all.filter(e => textOf(e) === t);
    if (!c.length) c = all.filter(e => textOf(e).includes(t));
    el = c.find(e => !c.some(o => o !== e && e.contains(o))) || null;
  } else {
    let list;
    try { list = document.querySelectorAll(sel); } catch (err) { return {error: 'not a valid CSS selector'}; }
    el = Array.from(list).find(visible) || null;
  }
  if (!el) return {found: false};
  if (mode > 0) el.scrollIntoView({block: 'center', inline: 'center'});
  if (mode > 1) el.focus();
  const r = el.getBoundingClientRect();
  return {found: true, x: r.left + r.width / 2, y: r.top + r.height / 2};
})(%1[0], %2))JS")
        .arg(QString::fromUtf8(quoted))
        .arg(mode);
}

// What an "expect" or "gone" step finds on the page: {ok, seen} (`seen`: the
// first visible match's text or value, or how many matched), or {error}.
QString checkScript(const proof::Step& step) {
    QJsonObject want{{QStringLiteral("sel"), step.value}, {QStringLiteral("gone"), step.action == QLatin1String("gone")}};
    if (step.text) want[QStringLiteral("text")] = *step.text;
    if (step.field) want[QStringLiteral("value")] = *step.field;
    const QByteArray arg = QJsonDocument(QJsonArray{want}).toJson(QJsonDocument::Compact);
    return QStringLiteral(R"JS((function(w) {
  // Shown: a box, and neither it nor an ancestor hidden, undisplayed or
  // fully transparent (a toast inside an opacity:0 wrapper isn't shown).
  const shown = e => !!e.checkVisibility &&
    e.checkVisibility({opacityProperty: true, visibilityProperty: true, contentVisibilityAuto: true});
  function visible(e) {
    if (!e.getBoundingClientRect) return false;
    const r = e.getBoundingClientRect();
    if (r.width <= 0 || r.height <= 0) return false;
    return shown(e);
  }
  const norm = s => (s || '').replace(/\s+/g, ' ').trim();
  // An element's text without its hidden parts: innerText keeps a
  // transparent child's text, so a shown parent would "show" it.
  // A select shows only its chosen options' labels, never the rest.
  function shownText(e) {
    if (e.tagName === 'SELECT')
      return Array.from(e.selectedOptions || []).map(o => o.label || o.text).join(', ');
    let out = '';
    for (const n of e.childNodes) {
      if (n.nodeType === Node.TEXT_NODE) out += n.data;
      else if (n.nodeType === Node.ELEMENT_NODE) {
        if (!shown(n)) continue;
        if (n.tagName === 'BR') { out += ' '; continue; }
        const inline = getComputedStyle(n).display.startsWith('inline');
        out += inline ? shownText(n) : ' ' + shownText(n) + ' ';
      }
    }
    return out;
  }
  const sel = w.sel;
  let found = [];
  if (sel.startsWith('text=')) {
    let t = norm(sel.slice(5));
    if (t.length > 1 && /^(".*"|'.*')$/.test(t)) t = norm(t.slice(1, -1));
    // Nothing to find: every element "includes" "" (parseSteps refuses it).
    if (!t) return {error: 'an empty "text=", with no text to find'};
    const textOf = e => norm(e.tagName === 'INPUT' && /^(button|submit|reset)$/i.test(e.type) ? e.value : shownText(e));
    // A select's options are found through the select, by its chosen labels.
    const all = Array.from(document.querySelectorAll('body, body *'))
      .filter(e => visible(e) && !(e.parentElement && e.parentElement.closest('select')));
    let c = all.filter(e => textOf(e) === t);
    if (!c.length) c = all.filter(e => textOf(e).includes(t));
    found = c.filter(e => !c.some(o => o !== e && e.contains(o)));
  } else {
    let list;
    try { list = document.querySelectorAll(sel); } catch (err) { return {error: 'not a valid CSS selector'}; }
    found = Array.from(list).filter(visible);
  }
  if (w.gone) return {ok: found.length === 0, seen: String(found.length)};
  if (!found.length) return {ok: false, none: true};
  // A form field's value: what an input or textarea holds, a select's
  // chosen option's value. Nothing else has one ("value" on an li, a meter
  // or a button isn't something typed or chosen).
  const valueOf = e => {
    if (e.tagName === 'TEXTAREA' || e.tagName === 'SELECT') return String(e.value);
    if (e.tagName === 'INPUT' && !/^(button|submit|reset|image)$/i.test(e.type)) return String(e.value);
    return null;
  };
  // What the person sees: an input's or textarea's text, the labels of a
  // select's chosen options (never their hidden values), a button's label,
  // otherwise the element's rendered text.
  const shownOf = e => {
    if (e.tagName === 'SELECT')
      return Array.from(e.selectedOptions || []).map(o => o.label || o.text).join(', ');
    if (e.tagName === 'TEXTAREA' || e.tagName === 'INPUT') {
      // A password shows dots, not what was typed; these others show no text.
      if (/^(password|checkbox|radio|hidden|file|color|range)$/i.test(e.type || '')) return '';
      return String(e.value);
    }
    return shownText(e);
  };
  if ('value' in w) {
    const v = found.map(valueOf);
    // Not a field now won't be one later: say so at once, not after polling.
    if (v.every(x => x === null))
      return {error: 'not a form field (an input, textarea or select), so it has no value; "text" checks what it shows'};
    return {ok: v.some(x => x === w.value), seen: v.find(x => x !== null)};
  }
  if ('text' in w) {
    const t = found.map(e => norm(shownOf(e)));
    // Blank text would be in anything (parseSteps refuses it).
    if (!norm(w.text)) return {error: 'expected to show blank text, which anything shows'};
    return {ok: t.some(x => x.includes(norm(w.text))), seen: t[0]};
  }
  return {ok: true};
})(%1[0]))JS")
        .arg(QString::fromUtf8(arg));
}

QString clipped(const QString& s) {
    const QString one = s.simplified();
    return one.size() > 120 ? one.left(119) + QStringLiteral("…") : one;
}

}  // namespace

Capture::Capture(Browser* browser, const QUrl& base, const QString& outDir, QObject* parent)
    : QObject(parent), m_browser(browser), m_base(base), m_outDir(outDir) {
    connect(browser, &Browser::pageEvent, this, [this](const QString& method, const QJsonObject& params) {
        if (method != QLatin1String("Runtime.exceptionThrown") || m_pageErrors.size() >= 10) return;
        const QJsonObject ex = params.value(QStringLiteral("exceptionDetails")).toObject();
        QString text = ex.value(QStringLiteral("exception")).toObject().value(QStringLiteral("description")).toString();
        if (text.isEmpty()) text = ex.value(QStringLiteral("text")).toString();
        text = text.section(QLatin1Char('\n'), 0, 0).trimmed();
        if (!text.isEmpty()) m_pageErrors << text;
    });
}

void Capture::run(const QList<QList<proof::Step>>& parts) {
    m_parts = parts;
    m_results.clear();
    m_part = -1;
    m_finished = false;
    m_shotWaiting = 0;
    QDir().mkpath(m_outDir);
    nextPart();
}

void Capture::nextPart() {
    if (m_finished) return;
    ++m_part;
    ++m_generation;
    if (m_part >= m_parts.size()) {
        m_finished = true;
        emit finished(m_results);
        return;
    }
    proof::Ran ran;
    ran.state = QStringLiteral("running");
    m_results << ran;
    m_step = -1;
    m_shotCount = 0;
    m_pageErrors.clear();
    m_partClock.start();
    // Each part starts on the site: at its own first "open", else at its root.
    const QList<proof::Step>& steps = m_parts[m_part];
    if (!steps.isEmpty() && steps.first().action == QLatin1String("open")) {
        nextStep();
        return;
    }
    arm();
    open(proof::Step{.action = QStringLiteral("open"), .value = QStringLiteral("/")});
}

void Capture::abort(const QString& why) {
    if (m_finished) return;
    m_finished = true;
    ++m_generation;  // nothing that was waiting goes on
    m_shotWaiting = 0;
    if (m_part >= 0 && m_part < m_parts.size() && m_results.size() == m_part + 1) {
        proof::Ran& ran = m_results.last();
        // A part already failing (its screenshot of the failure was being
        // taken) keeps what failed it.
        if (ran.state == QLatin1String("running")) {
            ran.state = QStringLiteral("failed");
            if (m_step < m_parts[m_part].size()) ran.failedStep = m_step;
            ran.note = m_step < 0 ? tr("couldn't open the site: %1").arg(why) : why;
        }
        ran.durationMs = m_partClock.elapsed();
        if (!m_pageErrors.isEmpty())
            ran.output = tr("Errors on the page:") + QLatin1Char('\n') + m_pageErrors.join(QLatin1Char('\n'));
    }
    while (m_results.size() < m_parts.size()) {
        proof::Ran r;
        r.state = QStringLiteral("error");
        r.note = tr("it didn't run: %1").arg(why);
        m_results << r;
    }
    m_part = int(m_parts.size());
    emit finished(m_results);
}

void Capture::arm() {
    m_stepClock.start();
    const quint64 gen = m_generation;
    QTimer::singleShot(stepTimeoutMs + 3000, this, [this, gen] {
        if (gen == m_generation) stepDone(tr("it took longer than %n s", nullptr, (stepTimeoutMs + 3000) / 1000));
    });
}

void Capture::nextStep() {
    ++m_step;
    ++m_generation;
    const QList<proof::Step>& steps = m_parts[m_part];
    proof::Ran& ran = m_results.last();
    if (m_step >= steps.size()) {
        auto finishPart = [this] {
            proof::Ran& ran = m_results.last();
            if (ran.state == QLatin1String("running")) ran.state = QStringLiteral("passed");
            ran.durationMs = m_partClock.elapsed();
            if (!m_pageErrors.isEmpty())
                ran.output = tr("Errors on the page:") + QLatin1Char('\n') + m_pageErrors.join(QLatin1Char('\n'));
            QTimer::singleShot(0, this, &Capture::nextPart);
        };
        const bool anyShot = std::any_of(ran.shots.cbegin(), ran.shots.cend(), [](const proof::Shot& s) { return !s.failure; });
        if (anyShot) return finishPart();
        // No "shot" step: the page as the steps left it.
        shot(tr("After the last step"), false, [this, finishPart](const QString& error) {
            if (!error.isEmpty()) {
                proof::Ran& ran = m_results.last();
                ran.state = QStringLiteral("failed");
                ran.note = tr("couldn't take a screenshot: %1").arg(error);
            }
            finishPart();
        });
        return;
    }
    arm();
    const quint64 gen = m_generation;
    const proof::Step& step = steps[m_step];
    if (step.action == QLatin1String("open")) open(step);
    else if (step.action == QLatin1String("click")) click(step);
    else if (step.action == QLatin1String("type")) type(step);
    else if (step.action == QLatin1String("wait")) wait(step);
    else if (step.action == QLatin1String("reload")) reload();
    else if (proof::checks(step)) check(step);
    else if (step.action == QLatin1String("shot")) shot(step.value, false, [this, gen](const QString& error) {
        if (gen == m_generation) stepDone(error);
    });
    else stepDone(tr("\"%1\" isn't a step").arg(step.action));
}

void Capture::stepDone(const QString& error) {
    ++m_generation;  // late replies for this step are dropped
    if (error.isEmpty()) {
        QTimer::singleShot(0, this, &Capture::nextStep);
        return;
    }
    proof::Ran& ran = m_results.last();
    ran.state = QStringLiteral("failed");
    // Before the first step: opening the site for a part with no "open" of its own.
    ran.failedStep = m_step;
    ran.note = m_step < 0 ? tr("couldn't open the site: %1").arg(error) : error;
    const QString caption = m_step < 0 ? tr("When the site didn't open") : tr("When step %1 failed").arg(m_step + 1);
    // The page as it was when it failed, then the next part.
    m_step = int(m_parts[m_part].size());  // nothing more of this part runs
    shot(caption, true, [this](const QString&) {
        proof::Ran& ran = m_results.last();
        ran.durationMs = m_partClock.elapsed();
        if (!m_pageErrors.isEmpty())
            ran.output = tr("Errors on the page:") + QLatin1Char('\n') + m_pageErrors.join(QLatin1Char('\n'));
        QTimer::singleShot(0, this, &Capture::nextPart);
    });
}

void Capture::open(const proof::Step& step) {
    const quint64 gen = m_generation;
    const QUrl url = siteUrl(m_base, step.value);
    if (!url.isValid()) return stepDone(tr("\"%1\" isn't a path on the site").arg(step.value));
    if (!m_browser) return stepDone(tr("the browser has stopped"));
    m_browser->call(QStringLiteral("Page.navigate"), {{QStringLiteral("url"), url.toString()}},
                    [this, gen, url](const QJsonObject& r, const QString& error) {
                        if (gen != m_generation) return;
                        if (!error.isEmpty()) return stepDone(error);
                        const QString failed = r.value(QStringLiteral("errorText")).toString();
                        if (!failed.isEmpty())
                            return stepDone(tr("couldn't open %1: %2").arg(url.toString(), failed));
                        settle([this, gen, url](const QString& error) {
                            if (gen != m_generation) return;
                            if (!error.isEmpty()) return stepDone(error);
                            checkStatus([this, gen](const QString& error) {
                                if (gen == m_generation) stepDone(error);
                            });
                        });
                    });
}

void Capture::checkStatus(std::function<void(const QString& error)> done) {
    const quint64 gen = m_generation;
    if (!m_browser) return done(tr("the browser has stopped"));
    // An error page is a page error.
    m_browser->evaluate(
        QStringLiteral("(() => { const n = performance.getEntriesByType('navigation')[0]; "
                       "return {status: n && n.responseStatus || 0, url: location.href}; })()"),
        [this, gen, done](const QJsonValue& v, const QString& error) {
            if (gen != m_generation) return;
            // The browser gone is a failure; the page's own trouble reading
            // it (a script that navigated away) isn't: its status is unknown.
            if (!error.isEmpty() && browserGone()) return done(error);
            const QJsonObject o = v.toObject();
            const int status = o.value(QStringLiteral("status")).toInt();
            if (status >= 400)
                return done(tr("%1 answered HTTP %2").arg(o.value(QStringLiteral("url")).toString()).arg(status));
            done({});
        });
}

void Capture::settle(std::function<void(const QString& error)> done) {
    const quint64 gen = m_generation;
    if (!m_browser) return done(tr("the browser has stopped"));
    m_browser->evaluate(QStringLiteral("document.readyState"), [this, gen, done](const QJsonValue& v,
                                                                              const QString& error) {
        if (gen != m_generation) return;
        if (!error.isEmpty() && browserGone()) return done(error);
        if (error.isEmpty() && v.toString() == QLatin1String("complete")) {
            // A moment for scripts to draw what they draw on load.
            QTimer::singleShot(200, this, [this, gen, done] {
                if (gen == m_generation) done({});
            });
            return;
        }
        // Otherwise (a page between documents can't be asked) it's asked again.
        if (m_stepClock.elapsed() > stepTimeoutMs) {
            QString why = tr("the page didn't finish loading within %n s", nullptr, stepTimeoutMs / 1000);
            if (!error.isEmpty()) why += QStringLiteral(" (") + error + QLatin1Char(')');
            return done(why);
        }
        QTimer::singleShot(100, this, [this, gen, done] {
            if (gen == m_generation) settle(done);
        });
    });
}

void Capture::locate(const QString& selector, bool focus, std::function<void(double, double, const QString&)> done) {
    const quint64 gen = m_generation;
    if (!m_browser) return done(0, 0, tr("the browser has stopped"));
    m_browser->evaluate(findScript(selector, focus ? 2 : 1), [this, gen, selector, focus, done](const QJsonValue& v,
                                                                                               const QString& error) {
        if (gen != m_generation) return;
        if (!error.isEmpty() && browserGone()) return done(0, 0, error);
        const QJsonObject o = v.toObject();
        if (o.contains(QStringLiteral("error")))
            return done(0, 0, tr("%1 is %2").arg(selector, o.value(QStringLiteral("error")).toString()));
        if (o.value(QStringLiteral("found")).toBool())
            return done(o.value(QStringLiteral("x")).toDouble(), o.value(QStringLiteral("y")).toDouble(), {});
        if (m_stepClock.elapsed() > stepTimeoutMs) {
            QString why = tr("nothing on the page matches %1 (waited %n s)", nullptr, stepTimeoutMs / 1000).arg(selector);
            if (!error.isEmpty()) why += QStringLiteral(" (") + error + QLatin1Char(')');
            return done(0, 0, why);
        }
        QTimer::singleShot(150, this, [this, gen, selector, focus, done] {
            if (gen == m_generation) locate(selector, focus, done);
        });
    });
}

void Capture::click(const proof::Step& step) {
    const quint64 gen = m_generation;
    locate(step.value, false, [this, gen](double x, double y, const QString& error) {
        if (gen != m_generation) return;
        if (!error.isEmpty()) return stepDone(error);
        auto mouse = [x, y](const char* type) {
            return QJsonObject{{QStringLiteral("type"), QLatin1String(type)},
                               {QStringLiteral("x"), x},
                               {QStringLiteral("y"), y},
                               {QStringLiteral("button"), QStringLiteral("left")},
                               {QStringLiteral("clickCount"), 1}};
        };
        m_browser->call(QStringLiteral("Input.dispatchMouseEvent"), mouse("mouseMoved"), [](const QJsonObject&, const QString&) {});
        m_browser->call(QStringLiteral("Input.dispatchMouseEvent"), mouse("mousePressed"), [](const QJsonObject&, const QString&) {});
        m_browser->call(QStringLiteral("Input.dispatchMouseEvent"), mouse("mouseReleased"),
                        [this, gen](const QJsonObject&, const QString& error) {
                            if (gen != m_generation) return;
                            if (!error.isEmpty()) return stepDone(error);
                            // What the click started (a navigation, a request) gets a moment.
                            QTimer::singleShot(250, this, [this, gen] {
                                if (gen != m_generation) return;
                                settle([this, gen](const QString& error) {
                                    if (gen == m_generation) stepDone(error);
                                });
                            });
                        });
    });
}

void Capture::type(const proof::Step& step) {
    const quint64 gen = m_generation;
    const QString text = step.value;
    auto insert = [this, gen, text] {
        m_browser->call(QStringLiteral("Input.insertText"), {{QStringLiteral("text"), text}},
                        [this, gen](const QJsonObject&, const QString& error) {
                            if (gen == m_generation) stepDone(error);
                        });
    };
    if (step.into.isEmpty()) {
        if (!m_browser) return stepDone(tr("the browser has stopped"));
        return insert();
    }
    locate(step.into, true, [this, gen, insert](double, double, const QString& error) {
        if (gen != m_generation) return;
        if (!error.isEmpty()) return stepDone(error);
        insert();
    });
}

void Capture::wait(const proof::Step& step) {
    const quint64 gen = m_generation;
    if (step.ms >= 0) {
        QTimer::singleShot(step.ms, this, [this, gen] {
            if (gen == m_generation) stepDone({});
        });
        return;
    }
    locate(step.value, false, [this, gen](double, double, const QString& error) {
        if (gen == m_generation) stepDone(error);
    });
}

void Capture::reload() {
    const quint64 gen = m_generation;
    if (!m_browser) return stepDone(tr("the browser has stopped"));
    // A mark on the old page: the new one has loaded once it's gone and the
    // document is complete.
    m_browser->evaluate(QStringLiteral("window.__cortlandReload = 1"), [this, gen](const QJsonValue&, const QString& error) {
        if (gen != m_generation) return;
        if (!error.isEmpty() && browserGone()) return stepDone(error);
        m_browser->call(QStringLiteral("Page.reload"), {}, [this, gen](const QJsonObject&, const QString& error) {
            if (gen != m_generation) return;
            if (!error.isEmpty()) return stepDone(error);
            auto poll = std::make_shared<std::function<void()>>();
            *poll = [this, gen, poll] {
                if (gen != m_generation || !m_browser) return;
                m_browser->evaluate(
                    QStringLiteral("!window.__cortlandReload && document.readyState === 'complete'"),
                    [this, gen, poll](const QJsonValue& v, const QString& error) {
                        if (gen != m_generation) return;
                        if (!error.isEmpty() && browserGone()) return stepDone(error);
                        if (error.isEmpty() && v.toBool()) {
                            // A moment for scripts to draw what they draw on load,
                            // and the reloaded page mustn't be an error page.
                            QTimer::singleShot(200, this, [this, gen] {
                                if (gen != m_generation) return;
                                checkStatus([this, gen](const QString& error) {
                                    if (gen == m_generation) stepDone(error);
                                });
                            });
                            return;
                        }
                        if (m_stepClock.elapsed() > stepTimeoutMs)
                            return stepDone(tr("the page didn't load again within %n s", nullptr, stepTimeoutMs / 1000));
                        QTimer::singleShot(100, this, [gen, poll, this] {
                            if (gen == m_generation) (*poll)();
                        });
                    });
            };
            (*poll)();
        });
    });
}

void Capture::check(const proof::Step& step) {
    const quint64 gen = m_generation;
    if (!m_browser) return stepDone(tr("the browser has stopped"));
    m_browser->evaluate(checkScript(step), [this, gen, step](const QJsonValue& v, const QString& error) {
        if (gen != m_generation) return;
        if (!error.isEmpty() && browserGone()) return stepDone(error);
        const QJsonObject o = v.toObject();
        if (o.contains(QStringLiteral("error")))
            return stepDone(tr("%1 is %2").arg(step.value, o.value(QStringLiteral("error")).toString()));
        if (error.isEmpty() && o.value(QStringLiteral("ok")).toBool()) return stepDone({});
        if (m_stepClock.elapsed() > stepTimeoutMs) {
            const QString seen = clipped(o.value(QStringLiteral("seen")).toString());
            const int waited = stepTimeoutMs / 1000;
            QString why;
            if (step.action == QLatin1String("gone"))
                why = tr("%1 is still on the page (waited %n s)", nullptr, waited).arg(step.value);
            else if (o.value(QStringLiteral("none")).toBool() || !error.isEmpty())
                why = tr("nothing on the page matches %1 (waited %n s)", nullptr, waited).arg(step.value);
            else if (step.field)
                why = tr("expected %1 to have the value \"%2\"; it has \"%3\"").arg(step.value, *step.field, seen);
            else
                why = tr("expected %1 to show \"%2\"; it shows \"%3\"").arg(step.value, step.text.value_or(QString()), seen);
            if (!error.isEmpty()) why += QStringLiteral(" (") + error + QLatin1Char(')');
            return stepDone(why);
        }
        QTimer::singleShot(150, this, [this, gen, step] {
            if (gen == m_generation) check(step);
        });
    });
}

void Capture::shot(const QString& label, bool failure, std::function<void(const QString&)> done) {
    if (!m_browser) return done(tr("the browser has stopped"));
    const int part = m_part;
    // A page whose renderer hangs never gives one: the run ends, as the
    // browser is no use to the parts after it either.
    const quint64 id = ++m_shotSeq;
    m_shotWaiting = id;
    QTimer::singleShot(shotTimeoutMs, this, [this, id] {
        if (id == m_shotWaiting) abort(tr("the screenshot timed out"));
    });
    m_browser->call(QStringLiteral("Page.captureScreenshot"), {{QStringLiteral("format"), QStringLiteral("png")}},
                    [this, id, part, label, failure, done](const QJsonObject& r, const QString& error) {
                        if (id != m_shotWaiting) return;
                        m_shotWaiting = 0;
                        if (part != m_part) return;
                        if (!error.isEmpty()) return done(error);
                        const QByteArray png = QByteArray::fromBase64(r.value(QStringLiteral("data")).toString().toLatin1());
                        const QString path =
                            QDir(m_outDir).filePath(QStringLiteral("%1-%2.png").arg(m_part + 1).arg(++m_shotCount));
                        QSaveFile f(path);
                        if (png.isEmpty() || !f.open(QIODevice::WriteOnly) || f.write(png) != png.size() || !f.commit())
                            return done(tr("couldn't save it to %1").arg(path));
                        proof::Ran& ran = m_results.last();
                        const QString caption = label.trimmed().isEmpty()
                                                    ? tr("Screenshot %1").arg(ran.shots.size() + 1)
                                                    : label.trimmed();
                        ran.shots << proof::Shot{caption, path, failure};
                        done({});
                    });
}

// --- all of it -------------------------------------------------------------------------

Shoot::Shoot(QObject* parent) : QObject(parent) {}

Shoot::~Shoot() {
    m_done = true;
    m_capture.reset();
    m_browser.reset();
    m_server.reset();
    m_profile.reset();  // after the browser that used it
}

void Shoot::start(const ShootOptions& options, const QList<QList<proof::Step>>& parts) {
    m_options = options;
    m_parts = parts;
    if (parts.isEmpty()) return finish({});
    if (options.browser.isEmpty())
        return failAll(tr("no Chromium-family browser is installed (Chrome, Chromium, Brave or Edge), so Cortland "
                          "can't take screenshots"));
    m_server = std::make_unique<Server>();
    connect(m_server.get(), &Server::failed, this,
            [this](const QString& why) { failAll(tr("the site didn't start: %1").arg(why)); });
    connect(m_server.get(), &Server::ready, this, [this] {
        // Its own folder (0700, a name no one can guess); one a killed
        // Cortland left behind goes in sweepOrphans.
        m_profile = std::make_unique<QTemporaryDir>(QDir(QDir::tempPath()).filePath(profilePrefix() + QStringLiteral("XXXXXX")));
        if (!m_profile->isValid())
            return failAll(tr("Cortland couldn't make a folder for the browser's profile: %1").arg(m_profile->errorString()));
        m_browser = std::make_unique<Browser>();
        connect(m_browser.get(), &Browser::failed, this, [this](const QString& why) {
            const QString name = QFileInfo(m_options.browser).fileName();
            // During the steps: the part that's running fails with it, now.
            if (m_capture) return m_capture->abort(tr("the browser (%1) stopped: %2").arg(name, why));
            failAll(tr("the browser (%1) didn't start: %2").arg(name, why));
        });
        connect(m_browser.get(), &Browser::ready, this, [this] {
            m_capture = std::make_unique<Capture>(m_browser.get(), m_options.serve.url, m_options.outDir);
            m_capture->stepTimeoutMs = m_options.stepTimeoutMs;
            m_capture->shotTimeoutMs = m_options.shotTimeoutMs;
            connect(m_capture.get(), &Capture::finished, this, &Shoot::finish);
            m_capture->run(m_parts);
        });
        m_browser->start(m_options.browser, m_profile->path(), m_options.serve.env, 1280, 800, m_options.serve.registry);
    });
    m_server->start(options.serve);
}

void Shoot::failAll(const QString& why) {
    QList<proof::Ran> out;
    for (qsizetype i = 0; i < m_parts.size(); ++i) {
        proof::Ran r;
        r.state = QStringLiteral("error");
        r.note = why;
        out << r;
    }
    finish(out);
}

void Shoot::finish(const QList<proof::Ran>& results) {
    if (m_done) return;
    m_done = true;
    if (m_browser) m_browser->stop();
    if (m_server) m_server->stop();
    // Never from within the call that started it.
    QTimer::singleShot(0, this, [this, results] { emit finished(results); });
}

void pruneShots(const QString& dir, int days) {
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addDays(-days);
    const QDir d(dir);
    for (const QFileInfo& f : d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot))
        if (f.lastModified().toUTC() < cutoff) QDir(f.absoluteFilePath()).removeRecursively();
}

}  // namespace proofsite
