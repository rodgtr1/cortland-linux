#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>
#include <QSemaphore>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent>

#include <algorithm>
#include <functional>
#include <future>
#include <QtTest>

#include <ghostty/vt.h>

#include <cerrno>
#include <cstring>
#include <poll.h>
#include <csignal>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "agentstate.h"
#include "agytrust.h"
#include "approvals.h"
#include "config.h"
#include "daemoncontrolclient.h"
#include "daemonprotocol.h"
#include "daemonpty.h"
#include "daemonserver.h"
#include "multiwindow.h"
#include "filetreemodel.h"
#include "gitbranch.h"
#include "gitpanelmodel.h"
#include "gitwatch.h"
#include "ipcserver.h"
#include "panelaunch.h"
#include "remotemux.h"
#include "shellintegration.h"
#include "remoteinstaller.h"
#include "remotetransport.h"
#include "remoteworkspacebackend.h"
#include "riskcenter.h"
#include "sandbox.h"
#include "searchmodel.h"
#include "sessionstore.h"
#include "singleinstance.h"
#include "queue.h"
#include "taskboard.h"
#include "turncoordinator.h"
#include "verify.h"
#include "panelayout.h"
#include "workspacebackend.h"
#include "worktrees.h"

namespace {

bool processAlive(pid_t pid) {
    if (pid <= 0) return false;
    return ::kill(pid, 0) == 0 || errno == EPERM;
}

// True once the process has exited, even if nothing has reaped it: PID 1 in a
// CI container may leave orphans as zombies, which kill(pid, 0) still finds.
bool processEnded(pid_t pid) {
    if (!processAlive(pid)) return true;
    QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) return !processAlive(pid);
    const QByteArray stat = f.readAll();
    if (stat.isEmpty()) return !processAlive(pid);  // reaped since it was opened
    // The state follows the command name, which is in parentheses.
    const QByteArray state = stat.mid(stat.lastIndexOf(')') + 2, 1);
    return state == "Z" || state == "X";
}

// Every process below `root`, root included, from /proc (all threads' children).
QList<pid_t> processTree(pid_t root) {
    QList<pid_t> out;
    QList<pid_t> queue{root};
    while (!queue.isEmpty() && out.size() < 256) {
        const pid_t pid = queue.takeFirst();
        if (pid <= 0 || out.contains(pid)) continue;
        out << pid;
        const QDir tasks(QStringLiteral("/proc/%1/task").arg(pid));
        for (const QString& tid : tasks.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QFile children(tasks.filePath(tid + QStringLiteral("/children")));
            if (!children.open(QIODevice::ReadOnly)) continue;
            for (const QByteArray& c : children.readAll().split(' '))
                if (const pid_t child = pid_t(c.trimmed().toLongLong()); child > 0) queue << child;
        }
    }
    return out;
}

QByteArray procText(pid_t pid, const char* name) {
    QFile f(QStringLiteral("/proc/%1/%2").arg(pid).arg(QLatin1String(name)));
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray pidNamespace(pid_t pid) {
    char buf[64] = {};
    const ssize_t n = ::readlink(QStringLiteral("/proc/%1/ns/pid").arg(pid).toLocal8Bit().constData(), buf, sizeof buf - 1);
    return n > 0 ? QByteArray(buf, int(n)) : QByteArray();
}

// Live (not zombie) processes in the pid namespace `ns`, from all of /proc.
QList<pid_t> livePidsInNamespace(const QByteArray& ns) {
    QList<pid_t> out;
    for (const QString& name : QDir(QStringLiteral("/proc")).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        const pid_t pid = pid_t(name.toInt(&ok));
        if (ok && pidNamespace(pid) == ns && !processEnded(pid)) out << pid;
    }
    return out;
}

// The pid of the daemon listening at `sock`, from the socket's peer credentials.
pid_t daemonPidAt(const QString& sock) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const QByteArray path = QFile::encodeName(sock);
    std::memcpy(addr.sun_path, path.constData(), std::min<size_t>(path.size(), sizeof addr.sun_path - 1));
    pid_t pid = 0;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) {
        ucred cred{};
        socklen_t len = sizeof cred;
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) pid = cred.pid;
    }
    ::close(fd);
    return pid;
}

// bwrap that can make the namespaces a sandboxed pane needs, or why not.
QString bwrapUnusable() {
    if (!Sandbox::available()) return QStringLiteral("bwrap not installed");
    QProcess probe;
    probe.start(Sandbox::bwrapPath(), {QStringLiteral("--ro-bind"), QStringLiteral("/"), QStringLiteral("/"),
                                       QStringLiteral("--unshare-pid"), QStringLiteral("--die-with-parent"),
                                       QStringLiteral("--"), QStringLiteral("/bin/true")});
    if (!probe.waitForFinished(3000) || probe.exitCode() != 0)
        return QStringLiteral("bwrap can't create namespaces here (user namespaces blocked)");
    return {};
}

// Runs DaemonServer on its own QThread so synchronous client handshakes on the
// test thread never deadlock against the server's QSocketNotifier event loop.
struct TestDaemon {
    QThread thread;
    cortlandd::DaemonServer* server = nullptr;

    explicit TestDaemon(const QString& sock, int idleMs = 30000,
                        int exitedRetentionMs = cortlandd::kDefaultExitedRetentionMs,
                        int maxRetainedExited = cortlandd::kMaxRetainedExitedSessions,
                        const QString& controlSock = {}, const QString& configPath = {},
                        bool remoteManaged = false, qsizetype replayCapacity = cortlandd::kDefaultReplayCapacity) {
        server = new cortlandd::DaemonServer(sock, idleMs, replayCapacity,
                                             exitedRetentionMs, maxRetainedExited, nullptr, controlSock, configPath,
                                             remoteManaged);
        server->moveToThread(&thread);
        thread.start();
    }
    ~TestDaemon() {
        if (server) {
            QMetaObject::invokeMethod(server, [this] {
                server->close();
                delete server;
                server = nullptr;
            }, Qt::BlockingQueuedConnection);
        }
        thread.quit();
        thread.wait();
    }
    bool listen() {
        bool ok = false;
        QMetaObject::invokeMethod(server, [this, &ok] { ok = server->listen(); }, Qt::BlockingQueuedConnection);
        return ok;
    }
    int sessionCount() {
        int n = 0;
        QMetaObject::invokeMethod(server, [this, &n] { n = server->sessionCount(); }, Qt::BlockingQueuedConnection);
        return n;
    }
    void setProtocolVersionForTest(uint32_t v) {
        QMetaObject::invokeMethod(server, [this, v] { server->setProtocolVersionForTest(v); },
                                  Qt::BlockingQueuedConnection);
    }
    void setBuildIdForTest(const QString& id) {
        QMetaObject::invokeMethod(server, [this, id] { server->setBuildIdForTest(id); },
                                  Qt::BlockingQueuedConnection);
    }
    void setRejectWindowAttachForTest(bool on) {
        QMetaObject::invokeMethod(server, [this, on] { server->setRejectWindowAttachForTest(on); },
                                  Qt::BlockingQueuedConnection);
    }
    void setDisableFsCapabilitiesForTest(bool on) {
        QMetaObject::invokeMethod(server, [this, on] { server->setDisableFsCapabilitiesForTest(on); },
                                  Qt::BlockingQueuedConnection);
    }
    void setDisableTakeoverForTest(bool on) {
        QMetaObject::invokeMethod(server, [this, on] { server->setDisableTakeoverForTest(on); },
                                  Qt::BlockingQueuedConnection);
    }
    bool ownsControlSocket() {
        bool v = false;
        QMetaObject::invokeMethod(server, [this, &v] { v = server->ownsControlSocket(); },
                                  Qt::BlockingQueuedConnection);
        return v;
    }
    bool hasAttachedWindow() {
        bool v = false;
        QMetaObject::invokeMethod(server, [this, &v] { v = server->hasAttachedWindow(); },
                                  Qt::BlockingQueuedConnection);
        return v;
    }
    QString lastError() {
        QString err;
        QMetaObject::invokeMethod(server, [this, &err] { err = server->lastError(); }, Qt::BlockingQueuedConnection);
        return err;
    }
    QPair<int, int> ptySize(const QString& sid) {
        QPair<int, int> v;
        QMetaObject::invokeMethod(server, [this, &v, sid] { v = server->sessionPtySizeForTest(sid); },
                                  Qt::BlockingQueuedConnection);
        return v;
    }
    QString sizeOwner(const QString& sid) {
        QString v;
        QMetaObject::invokeMethod(server, [this, &v, sid] { v = server->sessionSizeOwnerForTest(sid); },
                                  Qt::BlockingQueuedConnection);
        return v;
    }
};

// Step 4b helpers: a raw window control connection (handshake + WindowAttach)
// so a test can send exactly the WindowAttach fields it needs.
int rawWindowAttach(const QString& sock, const QJsonObject& req, QJsonObject& ackOut) {
    const QByteArray path = QFile::encodeName(sock);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.constData(), size_t(path.size()));
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    const QByteArray hello = cortlandd::encodeHello(cortlandd::kProtocolVersion);
    cortlandd::Frame f;
    if (!cortlandd::writeAllFd(fd, hello.constData(), hello.size(), 2000) ||
        !cortlandd::readFrameExactFd(fd, f, 2000) || f.type != cortlandd::FrameType::HelloAck) {
        ::close(fd);
        return -1;
    }
    const QByteArray attach = cortlandd::encodeJsonFrame(cortlandd::FrameType::WindowAttach, req);
    if (!cortlandd::writeAllFd(fd, attach.constData(), attach.size(), 2000) ||
        !cortlandd::readFrameExactFd(fd, f, 2000) || f.type != cortlandd::FrameType::WindowAttachAck) {
        ::close(fd);
        return -1;
    }
    ackOut = QJsonDocument::fromJson(f.payload).object();
    return fd;
}

// Reads StateEvents from a raw window connection until one of `kind` arrives
// (other kinds are skipped). Returns an empty object on timeout or EOF.
QJsonObject readStateEventOfKind(int fd, const QString& kind, int timeoutMs = 3000,
                                 QList<QJsonObject>* seen = nullptr) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        cortlandd::Frame f;
        if (!cortlandd::readFrameExactFd(fd, f, std::max(1, int(timeoutMs - t.elapsed())))) return {};
        if (f.type != cortlandd::FrameType::StateEvent) continue;
        const QJsonObject ev = QJsonDocument::fromJson(f.payload).object();
        if (seen) seen->append(ev);
        if (ev.value(QStringLiteral("kind")).toString() == kind) return ev;
    }
    return {};
}

void sendRawWindowUpdate(int fd, const QJsonObject& update) {
    const QByteArray frame = cortlandd::encodeJsonFrame(cortlandd::FrameType::WindowUpdate, update);
    (void)cortlandd::writeAllFd(fd, frame.constData(), frame.size(), 2000);
}

} // namespace

struct TakeoverFixture {
    std::unique_ptr<TestDaemon> oldDaemon;
    QString sid;
    pid_t childPid = 0;
};


// A cortlandd with one headless worker in a git repository whose check is
// check.sh: it passes when code.txt says "good". The worker's agent is `cat`
// into inbox.log; the test plays its turns through the control socket.
// A window for the queue's tests: it opens each pane cortlandd asks for
// (pane_split, beside a pane or as a tab of its own) as a session of its
// own, and answers every other request.
struct QueueWindow {
    DaemonControlClient& win;
    QString cwd;
    QList<QJsonObject> forwarded;
    std::vector<std::unique_ptr<DaemonPty>> ptys;
    QHash<QString, DaemonPty*> byPane;
    // Run each pane's own command (argv from pane_split) with `env` and its
    // CORTLAND_PANE_ID, rather than a sleep: fake workers and reviewers.
    bool runCommands = false;
    // Spawn them as command panes (argv in their metadata), as Cortland
    // starts an agent: busy, so mail is typed into them.
    bool commandPanes = false;
    QStringList env;
    // How long to wait before answering a pane_split (0: at once), as a
    // window opening the pane slowly.
    std::function<int(const QJsonObject&)> splitDelay;
    QObject context;  // gone with it, so is the connection

    QueueWindow(DaemonControlClient& w, const QString& dir) : win(w), cwd(dir) {
        QObject::connect(&win, &DaemonControlClient::forwardRequest, &context,
                         [this](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                             forwarded << req;
                             const int delay = splitDelay && req.value(QStringLiteral("action")).toString() ==
                                                                 QLatin1String("pane_split")
                                                   ? splitDelay(req)
                                                   : 0;
                             if (delay > 0)
                                 QTimer::singleShot(delay, &context, [this, reqId, req] { answer(reqId, req); });
                             else
                                 answer(reqId, req);
                         });
    }
    void answer(int reqId, const QJsonObject& req) {
        QJsonObject resp{{QStringLiteral("ok"), true}};
        if (req.value(QStringLiteral("action")).toString() == QLatin1String("pane_split")) {
            const QString paneId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            auto pty = std::make_unique<DaemonPty>();
            pty->setWindowToken(win.windowToken());
            QStringList argv;
            for (const QJsonValue& v : req.value(QStringLiteral("command")).toArray()) argv << v.toString();
            QJsonObject meta{{QStringLiteral("paneId"), paneId}, {QStringLiteral("cwd"), cwd}};
            if (commandPanes && runCommands && !argv.isEmpty())
                meta[QStringLiteral("argv")] = QJsonArray::fromStringList(argv);
            pty->setSpawnMetadata(meta);
            if (runCommands && !argv.isEmpty())
                pty->start(argv.first(), argv.mid(1), cwd,
                           env + QStringList{QStringLiteral("CORTLAND_PANE_ID=") + paneId}, 80, 24, 0, 0);
            else
                pty->start(QStringLiteral("/bin/sh"),
                           {QStringLiteral("-c"), QStringLiteral("exec sleep 120")}, cwd, {}, 80, 24, 0, 0);
            byPane.insert(paneId, pty.get());
            ptys.push_back(std::move(pty));
            resp[QStringLiteral("result")] =
                QJsonObject{{QStringLiteral("pane"), QJsonObject{{QStringLiteral("pane_id"), paneId}}}};
        }
        win.sendForwardResponse(reqId, resp);
    }
    QList<QJsonObject> requests(const QString& action) const {
        QList<QJsonObject> out;
        for (const QJsonObject& r : forwarded)
            if (r.value(QStringLiteral("action")).toString() == action) out << r;
        return out;
    }
};

struct HeadlessChecksRig {
    QTemporaryDir dir{QStringLiteral("/tmp/cd-hc-XXXXXX")};
    QByteArray oldState = qgetenv("XDG_STATE_HOME"), oldGit = qgetenv("GIT_CONFIG_GLOBAL");
    bool hadState = qEnvironmentVariableIsSet("XDG_STATE_HOME"), hadGit = qEnvironmentVariableIsSet("GIT_CONFIG_GLOBAL");
    QString sock = dir.filePath(QStringLiteral("d.sock")), ctrl = dir.filePath(QStringLiteral("c.sock"));
    QString repo = dir.filePath(QStringLiteral("repo")), leadPane = QStringLiteral("71717171-7171-4717-8717-717171717001");
    QString pane, session;
    std::unique_ptr<TestDaemon> daemon;
    std::function<QJsonObject(const QJsonObject&)> ipc;

    HeadlessChecksRig() {
        qputenv("XDG_STATE_HOME", dir.filePath(QStringLiteral("state")).toUtf8());
        write(QStringLiteral("gitconfig"), "[user]\nname = t\nemail = t@t\n");
        qputenv("GIT_CONFIG_GLOBAL", dir.filePath(QStringLiteral("gitconfig")).toUtf8());
        QDir().mkpath(repo);
        git({QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("-b"), QStringLiteral("main")});
        write(QStringLiteral("repo/code.txt"), "start\n");
        // Waits while `slow` exists, having left its own pid and a child's.
        write(QStringLiteral("check.sh"), "cd \"$(dirname \"$0\")\"\n"
                                          "echo run >> runs\n"
                                          "if [ -e slow ]; then sleep 60 & echo \"$$ $!\" > pids.tmp; mv pids.tmp pids; fi\n"
                                          "while [ -e slow ]; do sleep 0.05; done\n"
                                          "grep -q good repo/code.txt || { echo not-good-yet; exit 1; }\n");
        git({QStringLiteral("add"), QStringLiteral("-A")});
        git({QStringLiteral("commit"), QStringLiteral("-qm"), QStringLiteral("init")});
        write(QStringLiteral("repo/.git/info/exclude"), ".cortland/\n");
        write(QStringLiteral("config.toml"), "");
    }
    ~HeadlessChecksRig() {
        daemon.reset();
        if (hadState) qputenv("XDG_STATE_HOME", oldState); else qunsetenv("XDG_STATE_HOME");
        if (hadGit) qputenv("GIT_CONFIG_GLOBAL", oldGit); else qunsetenv("GIT_CONFIG_GLOBAL");
    }
    void write(const QString& name, const QByteArray& text) {
        const QString path = dir.filePath(name);
        QDir().mkpath(QFileInfo(path).path());
        QFile f(path);
        if (f.open(QIODevice::WriteOnly)) f.write(text);
    }
    QByteArray read(const QString& name) {
        QFile f(dir.filePath(name));
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }
    void remove(const QString& name) { QFile::remove(dir.filePath(name)); }
    QByteArray git(const QStringList& args) {
        QProcess p;
        p.setWorkingDirectory(repo);
        p.start(QStringLiteral("git"), args);
        p.waitForFinished(10000);
        return p.readAllStandardOutput();
    }
    void useChecks(const QByteArray& more = {}) {
        write(QStringLiteral("repo/.cortland/verify.toml"),
              "commands = [{ name = \"good\", run = \"sh " + dir.filePath(QStringLiteral("check.sh")).toUtf8() + "\" }]\n" + more);
    }
    int runs() { return int(read(QStringLiteral("runs")).count("run")); }
    int sent() { return int(read(QStringLiteral("inbox.log")).count("kind=\"checks\"")); }
    QJsonObject status() {
        QJsonObject o;
        QMetaObject::invokeMethod(daemon->server, [&] { o = daemon->server->checksForTest(pane); }, Qt::BlockingQueuedConnection);
        return o;
    }
    QString state() { return status().value(QStringLiteral("state")).toString(); }
    int tries() { return status().value(QStringLiteral("tries")).toInt(); }
    QList<pid_t> pids() {
        QList<pid_t> out;
        for (const QByteArray& p : read(QStringLiteral("pids")).simplified().split(' '))
            if (p.toInt() > 0) out << pid_t(p.toInt());
        return out;
    }
    bool listen(int idleMs = 30000) {
        daemon = std::make_unique<TestDaemon>(sock, idleMs, cortlandd::kDefaultExitedRetentionMs,
                                              cortlandd::kMaxRetainedExitedSessions, ctrl,
                                              dir.filePath(QStringLiteral("config.toml")));
        DaemonPty::setSocketPathOverride(sock);
        return daemon->listen();
    }
    // A lead session, and a worker with no pane beside it.
    bool spawn(const QJsonObject& more = {}) {
        {
            DaemonPty lead;
            lead.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadPane}, {QStringLiteral("cwd"), repo}});
            if (!lead.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 120")}, repo, {}, 80, 24, 0, 0))
                return false;
        }
        QJsonObject req{{QStringLiteral("action"), QStringLiteral("pane_split")},
                        {QStringLiteral("pane_id"), leadPane},
                        {QStringLiteral("direction"), QStringLiteral("right")},
                        {QStringLiteral("headless"), true},
                        {QStringLiteral("cwd"), repo},
                        {QStringLiteral("command"), QJsonArray{QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                             QStringLiteral("stty -echo; exec cat >> ") + dir.filePath(QStringLiteral("inbox.log"))}}};
        for (auto it = more.begin(); it != more.end(); ++it) req[it.key()] = it.value();
        const QJsonObject made = ipc(req).value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject();
        pane = made.value(QStringLiteral("pane_id")).toString();
        session = made.value(QStringLiteral("session_id")).toString();
        return !pane.isEmpty();
    }
    void report(const char* status) {
        ipc({{QStringLiteral("action"), QStringLiteral("agent_status")}, {QStringLiteral("pane_id"), pane},
             {QStringLiteral("status"), QString::fromLatin1(status)}, {QStringLiteral("protocol_version"), 2}});
    }
    int snapshots() {
        return int(git({QStringLiteral("for-each-ref"), QStringLiteral("--format=x"),
                        QStringLiteral("refs/worktree/cortland/turns/")}).count('x'));
    }
    // One turn that writes `text` to code.txt (nothing when empty).
    bool turn(const QByteArray& text) {
        const int before = snapshots();
        report("busy");
        if (!QTest::qWaitFor([&] { return snapshots() > before; }, 10000)) return false;
        if (!text.isEmpty()) write(QStringLiteral("repo/code.txt"), text);
        report("done");
        return true;
    }
    bool waitState(const char* want, int wantTries = -1) {
        return QTest::qWaitFor([&] { return state() == QLatin1String(want) && (wantTries < 0 || tries() == wantTries); }, 10000);
    }
};

// agy's files (agytrust.h) under `home` for one test, then the suite's again
// (initTestCase points them at a scratch home for every test).
struct AgyHome {
    QString prev = agytrust::homeForTesting();
    explicit AgyHome(const QString& home) { agytrust::setHomeForTesting(home); }
    ~AgyHome() { agytrust::setHomeForTesting(prev); }
    AgyHome(const AgyHome&) = delete;
    AgyHome& operator=(const AgyHome&) = delete;
};

// A follower of the public `events` stream (protocol §4) on a control
// socket, like cortland-api: lines() reads what has arrived so far.
struct EventsFollower {
    int fd = -1;
    QByteArray buf;
    QList<QJsonObject> seen;
    bool follow(const QString& sockPath, const QJsonObject& request) {
        fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const QByteArray enc = QFile::encodeName(sockPath);
        if (enc.size() >= qsizetype(sizeof(addr.sun_path))) return false;
        std::memcpy(addr.sun_path, enc.constData(), size_t(enc.size()));
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) return false;
        const QByteArray line = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
        return cortlandd::writeAllFd(fd, line.constData(), line.size(), 1000);
    }
    const QList<QJsonObject>& lines() {
        for (;;) {
            pollfd p{fd, POLLIN, 0};
            if (fd < 0 || ::poll(&p, 1, 0) <= 0) break;
            char tmp[4096];
            const ssize_t n = ::read(fd, tmp, sizeof(tmp));
            if (n <= 0) break;
            buf.append(tmp, n);
        }
        qsizetype nl;
        while ((nl = buf.indexOf('\n')) >= 0) {
            seen << QJsonDocument::fromJson(buf.left(nl)).object();
            buf.remove(0, nl + 1);
        }
        return seen;
    }
    QList<QJsonObject> ofType(const QString& type) {
        QList<QJsonObject> out;
        for (const QJsonObject& e : lines())
            if (e.value(QStringLiteral("type")).toString() == type) out << e;
        return out;
    }
    ~EventsFollower() {
        if (fd >= 0) ::close(fd);
    }
};

// A queue rig: [queue] on, a window that opens panes, and items.
// The test sets rig.ipc (wire) before ready().
struct QueueTabRig {
    HeadlessChecksRig rig;
    DaemonControlClient win;
    std::unique_ptr<QueueWindow> window;
    QString root, qdir;
    QByteArray worker = "sh";  // [queue] worker
    bool ready(const QByteArray& config) {
        rig.write(QStringLiteral("config.toml"), "[queue]\nenabled = true\nworker = \"" + worker + "\"\n" + config);
        if (!rig.listen()) return false;
        if (!win.attach(rig.sock, rig.ctrl, false, 3000)) return false;
        window = std::make_unique<QueueWindow>(win, rig.repo);
        root = QFileInfo(rig.repo).canonicalFilePath();
        qdir = queue::queueDir(root);
        return QDir().mkpath(qdir);
    }
    ~QueueTabRig() {
        DaemonPty::killAllSessions(rig.sock);
        win.detach();
    }
    void add(const QString& id, const QString& stack = {}) {
        queue::Item it;
        it.id = id;
        it.title = QStringLiteral("item ") + id;
        it.state = queue::State::Ready;
        it.stack = stack;
        queue::saveItem(qdir, it);
    }
    // A stack listing `items`, which add() puts in it.
    void addStack(const QString& id, const QString& title, const QStringList& items) {
        queue::Stack st;
        st.id = id;
        st.title = title;
        st.items = items;
        queue::createStack(qdir, st);
        for (const QString& item : items) add(item, id);
    }
    QJsonObject start() {
        return rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_start")}, {QStringLiteral("cwd"), root}});
    }
    QJsonObject status() {
        return rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_status")}, {QStringLiteral("cwd"), root}})
            .value(QStringLiteral("result")).toObject();
    }
    QString taskOf(const QString& id) {
        const auto item = queue::loadItem(qdir, id);
        return item ? item->task : QString();
    }
    QList<QJsonObject> splits() const { return window->requests(QStringLiteral("pane_split")); }
    // The tab of an item in no stack (add()'s title is "item <id>").
    static QString title(const QString& id) { return QStringLiteral("Queue · item %1").arg(id); }
};


// The agent review (docs/queue.md, "The reviewer"): a queue whose window
// runs each pane's command, a fake worker that reports (and again each time
// the test touches again-<id>), and a fake reviewer that gives the verdict in
// the rig's `verdict` file, after adding a fix item for follow_ups. Both
// first try a verdict from the worker's pane, which must be refused. The test
// sets q.rig.ipc (wire) before ready().
struct ReviewRig {
    QueueTabRig q;
    QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
    QList<QJsonObject> events;  // the window's queue events
    bool ready(const QByteArray& config) {
        if (!QFileInfo(ctl).isExecutable()) return false;
        if (!q.ready(config)) return false;
        q.window->runCommands = true;
        q.window->env = {QStringLiteral("CORTLAND_SOCKET_PATH=") + q.rig.ctrl, QStringLiteral("CTL=") + ctl,
                         QStringLiteral("PATH=/usr/bin:/bin")};
        QObject::connect(&q.win, &DaemonControlClient::stateEvent, &q.window->context, [this](const QJsonObject& e) {
            if (e.value(QStringLiteral("kind")).toString() == QLatin1String("queue")) events << e;
        });
        q.rig.write(QStringLiteral("worker.sh"),
                    "d=$(dirname \"$0\")\nbrief=${!#}\n"
                    "id=$(grep -o 'Do queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                    "sleep 1\n"
                    "\"$CTL\" queue verdict \"$id\" accept 'From the worker.' >\"$d/worker-verdict.out\" 2>&1\n"
                    "n=0\nwhile true; do\n  n=$((n+1))\n  \"$CTL\" report \"round $n\" >/dev/null 2>&1\n"
                    "  while [ ! -e \"$d/again-$id\" ]; do sleep 0.1; done\n  rm -f \"$d/again-$id\"\ndone\n");
        q.rig.write(QStringLiteral("reviewer.sh"),
                    "d=$(dirname \"$0\")\nbrief=${!#}\n"
                    "id=$(grep -o 'Review queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                    "printf '%s' \"$brief\" >\"$d/brief-$id.txt\"\n"
                    "v=$(cat \"$d/verdict\")\n"
                    "if [ \"$v\" = follow_ups ]; then \"$CTL\" queue add --fix-of \"$id\" 'Cover the empty case.' "
                    ">>\"$d/fix.out\" 2>&1; fi\n"
                    "\"$CTL\" queue verdict \"$id\" \"$v\" \"$(cat \"$d/verdict-text\")\" >>\"$d/verdict.out\" 2>&1\n"
                    "sleep 60\n");
        return true;
    }
    void verdict(const QByteArray& v, const QByteArray& text) {
        q.rig.write(QStringLiteral("verdict"), v);
        q.rig.write(QStringLiteral("verdict-text"), text);
    }
    void add(const QString& id) {
        queue::Item it;
        it.id = id;
        it.title = QStringLiteral("item ") + id;
        it.state = queue::State::Ready;
        it.worker = QStringLiteral("bash ") + q.rig.dir.filePath(QStringLiteral("worker.sh"));
        it.reviewBy = QStringLiteral("bash ") + q.rig.dir.filePath(QStringLiteral("reviewer.sh"));
        queue::saveItem(q.qdir, it);
        approve(it);
    }
    // Its worker and reviewer approved, as your Mark ready does (docs/queue.md, "By hand").
    void approve(const queue::Item& it) { QVERIFY(queue::TrustStore().trust(q.root, it)); }
    std::optional<queue::Item> item(const QString& id) { return queue::loadItem(q.qdir, id); }
    // A fake worker's first lines: into its item's worktree (the only item),
    // which it makes, as a window does when it opens the worker's pane. It
    // waits for the item to be running first: its worktree is written then,
    // and a report from before that is dropped (a slow machine can start the
    // worker first).
    static QByteArray inWorktree() {
        return "d=$(dirname \"$0\")\nf=$(ls \"$d\"/repo/.cortland/queue/q*.md | head -1)\n"
               "for i in $(seq 300); do grep -q '^state: *running' \"$f\" && break; sleep 0.1; done\nwt=$(sed -n 's/^worktree: *//p' \"$f\")\nbr=$(sed -n 's/^branch: *//p' \"$f\")\ngit -C \"$d/repo\" worktree add -q \"$wt\" \"$br\" 2>/dev/null || git -C \"$d/repo\" worktree add -q -b \"$br\" \"$wt\" main\ncd \"$wt\" || exit 1\n";
    }
    // The checks the queue ran (verify_run, which the window answers: pass).
    int checksRun() const { return int(q.window->requests(QStringLiteral("verify_run")).size()); }
    QJsonObject show(const QString& id) {
        return q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_show")}, {QStringLiteral("id"), id},
                          {QStringLiteral("cwd"), q.root}})
            .value(QStringLiteral("result")).toObject().value(QStringLiteral("item")).toObject();
    }
    QString taskFile(const QString& id) {
        const auto it = item(id);
        QFile f(QDir(taskboard::tasksDir(q.root, q.root)).filePath((it ? it->task : QString()) + QStringLiteral(".md")));
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }
    // A needs-you event for `id`, of `kind` when given (as LeadRig's).
    bool needsYou(const QString& id, const QString& kind = {}) const {
        for (const QJsonObject& ev : events) {
            const QJsonObject n = ev.value(QStringLiteral("needs")).toObject();
            if (n.value(QStringLiteral("id")).toString() == id &&
                (kind.isEmpty() || n.value(QStringLiteral("kind")).toString() == kind))
                return true;
        }
        return false;
    }
    QList<QJsonObject> reviewerSplits() const {
        QList<QJsonObject> out;
        for (const QJsonObject& s : q.splits())
            if (QJsonDocument(s.value(QStringLiteral("command")).toArray()).toJson().contains("reviewer.sh")) out << s;
        return out;
    }
};

// The lead (docs/queue.md, "The lead"): a planning agent's pane (lead.sh,
// an agent by OSC 666) adds the item from plan.md, so it leads it; each
// question typed into its pane is logged to lead-got, and once the test
// writes lead-reply ("answer" or "escalate", then the text) it replies with
// cortland-ctl (an escalation through the sandbox socket, which a lead's own
// pane may use too). With lead-die it ends right after adding. The worker
// (worker.sh) first tries to answer its own item, then asks (worker-mode:
// a question, "prompt", or "sandbox" for a denial) and logs what it's sent to
// worker-got. The test sets q.rig.ipc (wire) before ready().
struct LeadRig {
    QueueTabRig q;
    QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
    QString leadPane = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QList<QJsonObject> events;  // the window's queue events
    std::vector<std::unique_ptr<DaemonPty>> panes;
    QByteArray workerCommand;  // [queue]'s worker, when not worker.sh
    QStringList env() const {
        return {QStringLiteral("CORTLAND_SOCKET_PATH=") + q.rig.ctrl, QStringLiteral("CTL=") + ctl,
                QStringLiteral("SANDBOX_SOCK=") + cortlandd::sandboxControlSocketPath(q.rig.ctrl),
                QStringLiteral("PATH=/usr/bin:/bin")};
    }
    bool ready(const QByteArray& config) {
        if (!QFileInfo(ctl).isExecutable()) return false;
        // [queue]'s worker: an item an agent's pane adds can't name its own.
        q.worker = workerCommand.isEmpty() ? "bash " + q.rig.dir.filePath(QStringLiteral("worker.sh")).toUtf8()
                                           : workerCommand;
        if (!q.ready("review = \"off\"\n" + config)) return false;
        q.window->runCommands = true;
        q.window->commandPanes = true;
        q.window->env = env();
        QObject::connect(&q.win, &DaemonControlClient::stateEvent, &q.window->context, [this](const QJsonObject& e) {
            if (e.value(QStringLiteral("kind")).toString() == QLatin1String("queue")) events << e;
        });
        q.rig.write(QStringLiteral("worker.sh"),
                    "d=$(dirname \"$0\")\nbrief=${!#}\n"
                    // Started to draft an answer (Ask an agent): keeps its
                    // brief, and drafts what drafter-go says once it's there.
                    "case \"$brief\" in *\"it's your brief\"*)\n"
                    "  printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'\n"
                    "  id=$(grep -o 'queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $3}')\n"
                    "  cp \"$(grep -o '/[^ ]*/brief.md' <<<\"$brief\" | head -1)\" \"$d/drafter-brief.md\"\n"
                    "  while [ ! -e \"$d/drafter-go\" ]; do sleep 0.1; done\n"
                    "  \"$CTL\" queue draft \"$id\" \"$(head -1 \"$d/drafter-go\")\" --why \"$(tail -n +2 \"$d/drafter-go\")\" "
                    ">\"$d/drafter.out\" 2>&1\n"
                    "  sleep 60; exit 0 ;;\n"
                    "esac\n"
                    "id=$(grep -o 'Do queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                    "printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'\n"
                    "\"$CTL\" queue answer \"$id\" 'From the worker.' >\"$d/worker-answer.out\" 2>&1\n"
                    "case \"$(cat \"$d/worker-mode\" 2>/dev/null)\" in\n"
                    "  prompt) echo 'Allow this? 1. Yes 2. No'; printf '\\033]666;vte.ext.cortland.agent=ready\\033\\\\' ;;\n"
                    "  sandbox) \"$CTL\" ask 'sandbox denied: /usr/x is a read-only file system' >/dev/null ;;\n"
                    "  *) \"$CTL\" ask \"Should $id merge phase 1 from the card?\" >/dev/null ;;\n"
                    "esac\n"
                    "while IFS= read -r line; do printf '%s\\n' \"$line\" >>\"$d/worker-got\"; done\n");
        q.rig.write(QStringLiteral("lead.sh"),
                    "d=$(dirname \"$0\")\n"
                    "printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'\n"
                    "sleep 0.5\n"
                    "\"$CTL\" queue add --file \"$d/plan.md\" >\"$d/add.out\" 2>&1\n"
                    "[ -e \"$d/lead-die\" ] && exit 0\n"
                    "while IFS= read -r line; do\n"
                    "  printf '%s\\n' \"$line\" >>\"$d/lead-got\"\n"
                    "  case \"$line\" in *'kind=\"question\"'*)\n"
                    "    id=$(grep -o 'queue=\"q[a-z0-9]*\"' <<<\"$line\" | head -1 | cut -d'\"' -f2)\n"
                    "    ( while [ ! -e \"$d/lead-reply\" ]; do sleep 0.1; done\n"
                    "      verb=$(head -1 \"$d/lead-reply\"); text=$(tail -n +2 \"$d/lead-reply\")\n"
                    "      sock=$CORTLAND_SOCKET_PATH; [ \"$verb\" = escalate ] && sock=$SANDBOX_SOCK\n"
                    "      CORTLAND_SOCKET_PATH=$sock \"$CTL\" queue \"$verb\" \"$id\" \"$text\" >\"$d/lead.out\" 2>&1 ) & ;;\n"
                    // Asked to draft: each lead-draft<n> (answer, then why) is
                    // a queue draft, through the sandbox socket for n = 2.
                    "  *'kind=\"draft\"'*)\n"
                    "    id=$(grep -o 'queue=\"q[a-z0-9]*\"' <<<\"$line\" | head -1 | cut -d'\"' -f2)\n"
                    "    ( for n in 1 2; do while [ ! -e \"$d/lead-draft$n\" ]; do sleep 0.1; done\n"
                    "      sock=$CORTLAND_SOCKET_PATH; [ $n = 2 ] && sock=$SANDBOX_SOCK\n"
                    "      CORTLAND_SOCKET_PATH=$sock \"$CTL\" queue draft \"$id\" \"$(head -1 \"$d/lead-draft$n\")\" "
                    "--why \"$(tail -n +2 \"$d/lead-draft$n\")\" >\"$d/draft$n.out\" 2>&1; done ) & ;;\n"
                    "  esac\n"
                    "done\n");
        q.rig.write(QStringLiteral("plan.md"),
                    "---\ntitle: Phase 2\ndone_when: The worker asks and gets its answer.\n---\nDo phase 2.\n");
        return true;
    }
    // A pane of the window running `script` (bash), as cortlandd sees it;
    // `argv`: what Cortland launched it with, as its spawn metadata says
    // (`claude --resume <id>`), when not the script.
    QString pane(const QString& script, const QString& id = QUuid::createUuid().toString(QUuid::WithoutBraces),
                 const QStringList& argv = {}) {
        auto pty = std::make_unique<DaemonPty>();
        pty->setWindowToken(q.win.windowToken());
        // A command pane (argv), as a pane an agent was started in.
        pty->setSpawnMetadata(QJsonObject{
            {QStringLiteral("paneId"), id}, {QStringLiteral("cwd"), q.root},
            {QStringLiteral("argv"), argv.isEmpty() ? QJsonArray{QStringLiteral("bash"), QStringLiteral("-c"), script}
                                                    : QJsonArray::fromStringList(argv)}});
        if (!pty->start(QStringLiteral("/bin/bash"), {QStringLiteral("-c"), script}, q.root,
                        env() + QStringList{QStringLiteral("CORTLAND_PANE_ID=") + id}, 80, 24, 0, 0))
            return {};
        panes.push_back(std::move(pty));
        return id;
    }
    // An agent's pane launched with `argv`: its input goes to <name>-got,
    // and it answers a question with the text of <name>-reply once there.
    QString agentPane(const QStringList& argv, const QString& name) {
        const QString d = q.rig.dir.path();
        return pane(QStringLiteral("d=%1; printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; "
                                   "while IFS= read -r line; do printf '%s\\n' \"$line\" >>$d/%2-got; "
                                   "case \"$line\" in *'kind=\"question\"'*) "
                                   "id=$(grep -o 'queue=\"q[a-z0-9]*\"' <<<\"$line\" | head -1 | cut -d'\"' -f2); "
                                   "( while [ ! -e $d/%2-reply ]; do sleep 0.1; done; "
                                   "\"$CTL\" queue answer \"$id\" \"$(cat $d/%2-reply)\" >$d/%2.out 2>&1 ) & ;; esac; done")
                        .arg(d, name),
                    QUuid::createUuid().toString(QUuid::WithoutBraces), argv);
    }
    // A stack of two phases from plan.md, added by a lead pane launched with
    // `argv` that ends right after adding; {phase 1, phase 2}.
    QStringList startStackLead(const QStringList& argv) {
        q.rig.write(QStringLiteral("plan.md"),
                    "---\ntitle: Follow\nstack: true\ndone_when: The worker asks and gets its answer.\n---\n"
                    "Why.\n## Phase 1\nDo phase 1.\n## Phase 2\nDo phase 2.\n");
        q.rig.write(QStringLiteral("lead-die"), "");
        if (pane(QStringLiteral("exec bash ") + q.rig.dir.filePath(QStringLiteral("lead.sh")), leadPane, argv).isEmpty())
            return {};
        QStringList ids{QString(), QString()};
        QTest::qWaitFor([&] {
            for (const queue::Item& it : queue::loadItems(q.qdir))
                ids[it.title == QLatin1String("Phase 2") ? 1 : 0] = it.id;
            return !ids[0].isEmpty() && !ids[1].isEmpty();
        }, 10000);
        // Its pane gone before any question.
        QTest::qWaitFor([&] { return QFileInfo::exists(q.rig.dir.filePath(QStringLiteral("add.out"))); }, 5000);
        QTest::qWait(800);
        return ids;
    }
    std::optional<queue::Stack> stack(const QString& id) {
        const auto it = item(id);
        return it ? queue::loadStack(q.qdir, it->stack) : std::nullopt;
    }
    // The lead's pane adds plan.md; its item, once it's there.
    QString startLead() {
        if (pane(QStringLiteral("exec bash ") + q.rig.dir.filePath(QStringLiteral("lead.sh")), leadPane).isEmpty()) return {};
        QString id;
        QTest::qWaitFor([&] {
            const QList<queue::Item> items = queue::loadItems(q.qdir);
            if (!items.isEmpty()) id = items.first().id;
            return !id.isEmpty();
        }, 10000);
        return id;
    }
    bool run(const QString& id) {
        const QJsonObject ready = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ready")},
                                             {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}});
        return ready.value(QStringLiteral("ok")).toBool() && q.start().value(QStringLiteral("ok")).toBool();
    }
    std::optional<queue::Item> item(const QString& id) { return queue::loadItem(q.qdir, id); }
    QJsonObject show(const QString& id) {
        return q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_show")}, {QStringLiteral("id"), id},
                          {QStringLiteral("cwd"), q.root}})
            .value(QStringLiteral("result")).toObject().value(QStringLiteral("item")).toObject();
    }
    QString taskFile(const QString& id) {
        const auto it = item(id);
        QFile f(QDir(taskboard::tasksDir(q.root, q.root)).filePath((it ? it->task : QString()) + QStringLiteral(".md")));
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }
    // A needs-you event for `id`, of `kind` when given.
    bool needsYou(const QString& id, const QString& kind = {}) const {
        for (const QJsonObject& ev : events) {
            const QJsonObject n = ev.value(QStringLiteral("needs")).toObject();
            if (n.value(QStringLiteral("id")).toString() == id &&
                (kind.isEmpty() || n.value(QStringLiteral("kind")).toString() == kind))
                return true;
        }
        return false;
    }
};

// A question asked of a lead before a restart (a fresh cortlandd, the
// item file on disk), on a LeadRig. The test sets r.q.rig.ipc (wire).
struct AskedRig {
    LeadRig r;
    QString root;
    bool ready() {
        if (!r.ready("")) return false;
        root = r.q.root;
        return true;
    }
    // A lead pane that waits for `go`, then sends `verb` for `id`.
    QString lead(const QString& verb, const QString& id) {
        return r.pane(QStringLiteral("d=%1; while [ ! -e $d/go ]; do sleep 0.1; done; "
                                     "\"$CTL\" queue %2 %3 'Use the stack.' >$d/lead.out 2>&1; sleep 60")
                          .arg(r.q.rig.dir.path(), verb, id));
    }
    void asked(const QString& id, const QString& leadPane, const QString& task = {}, const QString& workerId = {}) {
        queue::Item it;
        it.id = id;
        it.title = QStringLiteral("item ") + id;
        it.state = queue::State::Blocked;
        it.reason = QStringLiteral("Should it merge phase 1?");
        it.lead = leadPane;
        it.leadAsked = QStringLiteral("2026-01-02T03:04:05.000Z");
        it.task = task;
        it.workerId = workerId;
        queue::saveItem(r.q.qdir, it);
    }
};

// A window's risky change alarm, on a HeadlessChecksRig's cortlandd.
struct RiskWindow {
    DaemonControlClient client;
    RiskCenter center;
    TurnCoordinator turns;
    QSet<QString> panes;               // open here
    QHash<QString, QString> sessions;  // by pane
    QStringList errors;                // what ignoring answered
    QByteArray heard;                  // every event and snapshot

    explicit RiskWindow(bool hasRisk = true, const QString& store = {}) : center(nullptr, store) {
        center.setEnvironment({[this, hasRisk](const QJsonObject& o) {
                                   if (!hasRisk || !client.isAttached() || !client.hasCapability(QStringLiteral("risk_alarm"))) return false;
                                   client.sendWindowUpdate(o);
                                   return true;
                               },
                               [this](const QString& p) { return sessions.value(p); },
                               [this](const QString& p) { return panes.contains(p); }, false});
        turns.setScans([this](const QString& p) { return panes.contains(p) && center.enabled(); });
        QObject::connect(&turns, &TurnCoordinator::turnScanned, &center, &RiskCenter::turnScanned);
        QObject::connect(&turns, &TurnCoordinator::snapshotFinished, &center, [this](const QString& p, const QString& commit) {
            if (!commit.isEmpty()) center.turnStarted(p, turns.savePane(p));
        });
        QObject::connect(&client, &DaemonControlClient::stateEvent, &center, [this](const QJsonObject& e) {
            heard += QJsonDocument(e).toJson();
            if (e.value(QStringLiteral("kind")).toString() == QLatin1String("turn_released"))
                turns.restoreBaseline(e.value(QStringLiteral("paneId")).toString(), e.value(QStringLiteral("baseline")).toObject());
            center.applyStateEvent(e);
        });
        QObject::connect(&center, &RiskCenter::ignoreDone, &center, [this](const QString&, const QString& e) { errors << e; });
    }
    bool attach(const HeadlessChecksRig& rig) {
        client.setMultiAttach(true);
        if (!client.attach(rig.sock, rig.ctrl, false, 2000)) return false;
        heard += QJsonDocument(client.snapshot()).toJson();
        center.applySnapshot(client.snapshot());
        const QJsonObject all = client.snapshot().value(QStringLiteral("sessions")).toObject();
        for (auto it = all.begin(); it != all.end(); ++it) sessions[it->toObject().value(QStringLiteral("paneId")).toString()] = it.key();
        return true;
    }
    QStringList messages(const QString& pane) const {
        QStringList out;
        for (const QVariant& v : center.warnings(pane)) out << v.toMap().value(QStringLiteral("message")).toString();
        return out;
    }
    void ignoreFirst(const QString& pane, const char* scope) {
        center.ignore(pane, center.warnings(pane).first().toMap().value(QStringLiteral("id")).toString(), QString::fromLatin1(scope));
    }
    // A turn of a pane's agent here.
    void turn(const QString& pane, const QString& dir, const std::function<void()>& work) {
        turns.agentStateChanged(pane, turns::AgentState::Working, true, dir);
        turns.waitForSnapshots();
        work();
        QSignalSpy scanned(&turns, &TurnCoordinator::turnScanned);
        turns.agentStateChanged(pane, turns::AgentState::Done, true, dir);
        QVERIFY(QTest::qWaitFor([&] { return scanned.size() == 1; }, 15000));
    }
};

// Put together here, so this file holds nothing that looks like a key.
QByteArray fakeStripeKey() { return QByteArray("sk_") + "live_" + QByteArray("a1B2c3D4").repeated(3); }

class DaemonTests : public QObject {
    Q_OBJECT

    // agy's settings and Cortland's ledger of them for the whole suite.
    QTemporaryDir m_agyHome{QStringLiteral("/tmp/cd-agyhome-XXXXXX")};
    // git or gh the queue ran on the event loop before this test
    // (DaemonServer::queueGitOnMainThreadForTest): none, in any test.
    int m_queueGitOnMainBefore = 0;

private slots:
    // No test reads or writes the person's ~/.gemini or Cortland's ledger
    // under ~/.local/state (agytrust.h): worktree_remove, queue Accept, Drop
    // and retry, and agy spawns in a worktree all reach them, in any test.
    void initTestCase() {
        QVERIFY(m_agyHome.isValid());
        agytrust::setHomeForTesting(m_agyHome.path());
        QVERIFY(agytrust::settingsPath().startsWith(m_agyHome.path() + QLatin1Char('/')));
        QVERIFY(agytrust::ledgerPath().startsWith(m_agyHome.path() + QLatin1Char('/')));
    }

    void init() {
        m_queueGitOnMainBefore = cortlandd::DaemonServer::queueGitOnMainThreadForTest();
        DaemonPty::setRemoteTransport(nullptr);
        DaemonPty::resetTakeoverStateForTest();
        DaemonPty::setAutoStartEnabled(false);
        DaemonPty::setSocketPathOverride({});
        DaemonPty::setControlSocketPathOverride({});
        DaemonPty::setDefaultWindowToken({});
    }

    void cleanup() {
        DaemonPty::setRemoteTransport(nullptr);
        DaemonPty::resetTakeoverStateForTest();
        DaemonPty::setSocketPathOverride({});
        DaemonPty::setControlSocketPathOverride({});
        DaemonPty::setDefaultWindowToken({});
        DaemonPty::setAutoStartEnabled(true);
        // The queue's git and gh run off the event loop, which multiplexes
        // every PTY and control socket.
        QCOMPARE(cortlandd::DaemonServer::queueGitOnMainThreadForTest(), m_queueGitOnMainBefore);
    }

    void replayBufferWrapsFifo() {
        cortlandd::ReplayBuffer buf(10);
        buf.append("12345");
        QCOMPARE(buf.snapshot(), QByteArray("12345"));
        buf.append("67890");
        QCOMPARE(buf.snapshot(), QByteArray("1234567890"));
        buf.append("abc");
        QCOMPARE(buf.snapshot(), QByteArray("4567890abc"));
        buf.append("0123456789xyz");
        QCOMPARE(buf.snapshot(), QByteArray("3456789xyz"));
    }

    // A replay that lost its oldest bytes starts with CAN and without the
    // orphaned UTF-8 continuation bytes; an unwrapped replay is unchanged.
    void replayStartsCleanAfterRingWraps() {
        QCOMPARE(cortlandd::cleanReplayStart(QByteArray("\xa9\x80hi"), true), QByteArray("\x18hi"));
        QCOMPARE(cortlandd::cleanReplayStart(QByteArray("\xa9hi"), false), QByteArray("\xa9hi"));

        QTemporaryDir dir(QStringLiteral("/tmp/cd-wrap-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions, {},
                          {}, false, 64);
        QVERIFY2(server.listen(), qPrintable(server.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        // 40 two-byte characters then "Z": 81 bytes into a 64-byte ring, so
        // the replay starts at byte 17, the second half of a character.
        auto startAndDetach = [&](const QString& script, const QByteArray& marker) {
            DaemonPty first;
            QByteArray out;
            connect(&first, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            if (!first.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), script}, dir.path(), {}, 80, 24, 0, 0))
                return QString();
            if (!QTest::qWaitFor([&] { return out.contains(marker); }, 3000)) return QString();
            return first.sessionId();
        };
        auto reattachReplay = [&](const QString& sid) {
            DaemonPty second;
            QByteArray replay;
            QSignalSpy done(&second, &DaemonPty::replayDone);
            connect(&second, &PtyBackend::output, this, [&](const QByteArray& d) {
                if (second.isReplaying()) replay += d;
            });
            if (!second.attach(sid, 80, 24, 0, 0)) return QByteArray("attach failed");
            if (!done.wait(3000) && done.isEmpty()) return QByteArray("no ReplayDone");
            second.closeSession();
            return replay;
        };

        const QString wrapped = startAndDetach(
            QStringLiteral("for i in $(seq 40); do printf '\\303\\251'; done; printf Z; sleep 30"), "Z");
        QVERIFY(!wrapped.isEmpty());
        const QByteArray wrappedReplay = reattachReplay(wrapped);
        QVERIFY2(wrappedReplay.startsWith("\x18\xc3\xa9"), wrappedReplay.toHex().constData());
        QVERIFY(wrappedReplay.endsWith("Z"));
        QCOMPARE(wrappedReplay.size(), 1 + 64 - 1);

        const QString small = startAndDetach(QStringLiteral("printf 'small-\\303\\251'; sleep 30"), "small");
        QVERIFY(!small.isEmpty());
        QCOMPARE(reattachReplay(small), QByteArray("small-\xc3\xa9"));
    }

    void frameRoundTripBinary() {
        const QByteArray payload("\x00\x01\xff\xfehello\x00world", 15);
        QByteArray wire = cortlandd::encodeFrame(cortlandd::FrameType::Output, payload);
        wire += cortlandd::encodeResize(120, 40, 960, 640);

        // Feed byte-by-byte to verify partial frame buffering.
        QByteArray partial;
        cortlandd::Frame out;
        for (qsizetype i = 0; i < 10; ++i) {
            partial.append(wire[i]);
            QCOMPARE(cortlandd::decodeFrame(partial, out), cortlandd::DecodeResult::NeedMore);
        }
        partial.append(wire.mid(10));
        QCOMPARE(cortlandd::decodeFrame(partial, out), cortlandd::DecodeResult::Ok);
        QCOMPARE(out.type, cortlandd::FrameType::Output);
        QCOMPARE(out.payload, payload);

        QCOMPARE(cortlandd::decodeFrame(partial, out), cortlandd::DecodeResult::Ok);
        QCOMPARE(out.type, cortlandd::FrameType::Resize);
        int c = 0, r = 0, pw = 0, ph = 0;
        QVERIFY(cortlandd::decodeResize(out.payload, c, r, pw, ph));
        QCOMPARE(c, 120);
        QCOMPARE(r, 40);
        QCOMPARE(pw, 960);
        QCOMPARE(ph, 640);
        QVERIFY(partial.isEmpty());
    }

    void spawnAndOutput() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY2(server.listen(), qPrintable(server.lastError()));

        // Verify socket permissions are 0600.
        struct stat st {};
        QCOMPARE(::stat(QFile::encodeName(sock).constData(), &st), 0);
        QCOMPARE(int(st.st_mode & 0777), 0600);

        DaemonPty::setSocketPathOverride(sock);
        DaemonPty client;
        QByteArray out;
        connect(&client, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
        QSignalSpy done(&client, &PtyBackend::finished);

        QVERIFY2(client.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo hello-daemon; exit 7")},
                              dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(client.lastError()));
        QVERIFY(client.pid() > 0);
        QVERIFY(!client.sessionId().isEmpty());
        QVERIFY(done.wait(3000));
        QCOMPARE(done.first().first().toInt(), 7);
        QVERIFY2(out.contains("hello-daemon"), out.constData());
    }

    void writeAndResize() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        DaemonPty client;
        QByteArray out;
        connect(&client, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });

        QVERIFY(client.start(QStringLiteral("/bin/sh"), {}, dir.path(), {}, 80, 24, 0, 0));
        client.write("echo INPUT_OK\n");
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("INPUT_OK"), 3000);

        client.resize(111, 37, 888, 592);
        QTest::qWait(50);
        client.write("stty size\n");
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("37 111"), 3000);

        client.closeSession();
    }

    void detachAndReattachWithReplay() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        QString sessionId;
        pid_t originalPid = 0;

        {
            DaemonPty first;
            QByteArray firstOut;
            connect(&first, &PtyBackend::output, this, [&](const QByteArray& d) { firstOut += d; });
            const QString script = QStringLiteral(
                "echo BEFORE_DETACH; sleep 0.25; echo DURING_DETACH; sleep 0.25; echo AFTER_REATTACH; sleep 30");
            QVERIFY(first.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), script}, dir.path(), {}, 80, 24, 0, 0));
            sessionId = first.sessionId();
            originalPid = first.pid();
            QTRY_VERIFY_WITH_TIMEOUT(firstOut.contains("BEFORE_DETACH"), 3000);
            // first goes out of scope here WITHOUT calling closeSession(): detach!
        }

        // Process must stay alive and daemon must keep draining output while detached.
        QVERIFY(processAlive(originalPid));
        QCOMPARE(server.sessionCount(), 1);
        QTest::qWait(350);
        QVERIFY(processAlive(originalPid));

        // Reattach a second client and verify same pid + replayed output + live output.
        DaemonPty second;
        QByteArray secondOut;
        connect(&second, &PtyBackend::output, this, [&](const QByteArray& d) { secondOut += d; });
        QVERIFY2(second.attach(sessionId, 80, 24, 0, 0), qPrintable(second.lastError()));
        QCOMPARE(second.pid(), originalPid);
        QTRY_VERIFY_WITH_TIMEOUT(secondOut.contains("BEFORE_DETACH") && secondOut.contains("DURING_DETACH") &&
                                     secondOut.contains("AFTER_REATTACH"),
                                 3000);

        second.closeSession();
    }

    void killOnPaneClose() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        DaemonPty client;
        QVERIFY(client.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 60")},
                             dir.path(), {}, 80, 24, 0, 0));
        const pid_t pid = client.pid();
        QVERIFY(processAlive(pid));
        QCOMPARE(server.sessionCount(), 1);

        client.closeSession();
        QTRY_COMPARE_WITH_TIMEOUT(server.sessionCount(), 0, 2000);
        QTRY_VERIFY_WITH_TIMEOUT(!processAlive(pid), 2000);
    }

    // A window closing a pane sends Kill and hangs up, sometimes before the
    // daemon reads either: the Kill and the hang-up then come in one read.
    // The Kill still counts (it was dropped, leaving the closed pane's shell
    // running, detached, about one close in two).
    void killThenHangUpInOneReadStillKills() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        DaemonPty pane;
        QVERIFY(pane.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 60")},
                           dir.path(), {}, 80, 24, 0, 0));
        const pid_t pid = pane.pid();
        const QByteArray sid = pane.sessionId().toUtf8();
        QVERIFY(!sid.isEmpty());

        const QByteArray b = QFile::encodeName(sock);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, b.constData(), size_t(b.size()));
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        QVERIFY(fd >= 0);
        QCOMPARE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        const QByteArray hello = cortlandd::encodeHello(cortlandd::kProtocolVersion);
        QVERIFY(cortlandd::writeAllFd(fd, hello.constData(), hello.size(), 2000));
        cortlandd::Frame f;
        QVERIFY(cortlandd::readFrameExactFd(fd, f, 2000) && f.type == cortlandd::FrameType::HelloAck);

        // Hold the daemon's thread while the Kill goes out and the socket
        // closes, so it reads both at once.
        QSemaphore held, release;
        QMetaObject::invokeMethod(server.server, [&] {
            held.release();
            release.acquire();
        });
        held.acquire();
        const QByteArray kill = cortlandd::encodeFrame(cortlandd::FrameType::Kill, sid);
        const bool wrote = cortlandd::writeAllFd(fd, kill.constData(), kill.size(), 2000);
        ::close(fd);
        release.release();
        QVERIFY(wrote);

        QTRY_COMPARE_WITH_TIMEOUT(server.sessionCount(), 0, 2000);
        QTRY_VERIFY_WITH_TIMEOUT(!processAlive(pid), 2000);
    }

    void idleExit() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 200);
        QSignalSpy idle(server.server, &cortlandd::DaemonServer::idleTimeout);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        {
            DaemonPty client;
            QVERIFY(client.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                                 dir.path(), {}, 80, 24, 0, 0));
            // Must not time out while a session is alive.
            QTest::qWait(350);
            QCOMPARE(idle.count(), 0);
            client.closeSession();
        }
        // Now no sessions and no clients: idleTimeout must fire.
        QVERIFY(idle.wait(1500));
    }

    void versionMismatch() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        // Client protocol version newer than server's supported range must be rejected.
        DaemonPty client;
        client.setProtocolVersionForTest(99);
        QVERIFY(!client.start(QStringLiteral("/bin/sh"), {}, dir.path(), {}, 80, 24, 0, 0));
        QVERIFY2(client.versionMismatch(), qPrintable(client.lastError()));
        QVERIFY2(client.lastError().contains(QStringLiteral("mismatch"), Qt::CaseInsensitive),
                 qPrintable(client.lastError()));

        DaemonPty attachClient;
        attachClient.setProtocolVersionForTest(99);
        QVERIFY(!attachClient.attach(QStringLiteral("abc"), 80, 24, 0, 0));
        QVERIFY(attachClient.versionMismatch());
        QVERIFY2(attachClient.lastError().contains(QStringLiteral("mismatch"), Qt::CaseInsensitive),
                 qPrintable(attachClient.lastError()));

        // Server v2 must accept a v1 client within its supported range [1..2].
        DaemonPty v1Client;
        v1Client.setProtocolVersionForTest(1);
        QVERIFY2(v1Client.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo V1_OK")},
                                dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(v1Client.lastError()));
        v1Client.closeSession();
    }

    void killAllSessionsStopsEverything() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        pid_t pid1 = 0, pid2 = 0;
        {
            DaemonPty c1, c2;
            QVERIFY(c1.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 60")},
                             dir.path(), {}, 80, 24, 0, 0));
            QVERIFY(c2.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 60")},
                             dir.path(), {}, 80, 24, 0, 0));
            pid1 = c1.pid();
            pid2 = c2.pid();
        }
        QCOMPARE(server.sessionCount(), 2);
        QVERIFY(DaemonPty::killAllSessions(sock));
        QTRY_COMPARE_WITH_TIMEOUT(server.sessionCount(), 0, 2000);
        QTRY_VERIFY_WITH_TIMEOUT(!processAlive(pid1) && !processAlive(pid2), 2000);
    }

    void sandboxHidesDaemonSocket() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-sb-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        // Env allowlist must never keep CORTLAND_DAEMON_SOCKET or CORTLAND_DAEMON_BIN.
        const QStringList unset = Sandbox::envToUnset(
            {QStringLiteral("CORTLAND_DAEMON_SOCKET"), QStringLiteral("CORTLAND_DAEMON_BIN"),
             QStringLiteral("CORTLAND_PANE_ID")});
        QVERIFY(unset.contains(QStringLiteral("CORTLAND_DAEMON_SOCKET")));
        QVERIFY(unset.contains(QStringLiteral("CORTLAND_DAEMON_BIN")));
        QVERIFY(!unset.contains(QStringLiteral("CORTLAND_PANE_ID")));

        // buildArgs must mask the daemon socket with /dev/null even when its
        // parent directory is explicitly mounted via extraReadWrite.
        Sandbox::Options opts;
        opts.homeDir = dir.filePath(QStringLiteral("home"));
        QDir().mkpath(opts.homeDir);
        opts.workspaceRoot = dir.filePath(QStringLiteral("ws"));
        QDir().mkpath(opts.workspaceRoot);
        opts.extraReadWrite = {dir.path()};
        opts.daemonSocketPath = sock;
        opts.unsetEnv = unset;
        const QStringList args = Sandbox::buildArgs(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("true")}, opts);
        bool masked = false;
        for (int i = 0; i + 2 < args.size(); ++i) {
            if (args[i] == QStringLiteral("--ro-bind") && args[i + 1] == QStringLiteral("/dev/null") &&
                args[i + 2] == sock) {
                masked = true;
                break;
            }
        }
        QVERIFY2(masked, qPrintable(args.join(' ')));

        // If bwrap works in this environment, verify from inside the sandbox
        // that the daemon socket path is NOT a Unix socket (masked by /dev/null).
        if (Sandbox::available()) {
            QProcess probe;
            probe.start(Sandbox::bwrapPath(),
                        {QStringLiteral("--ro-bind"), QStringLiteral("/"), QStringLiteral("/"),
                         QStringLiteral("--unshare-pid"), QStringLiteral("--"), QStringLiteral("/bin/true")});
            if (probe.waitForFinished(3000) && probe.exitCode() == 0) {
                QProcess p;
                const QString check = QStringLiteral("test ! -S '%1' && test -c '%1'").arg(sock);
                p.start(Sandbox::bwrapPath(), Sandbox::buildArgs(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), check}, opts));
                QVERIFY(p.waitForFinished(5000));
                QCOMPARE(p.exitCode(), 0);
            }
        }
    }

    void configKeepRunningOnQuit() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("config.toml"));
        Config def(path);
        QVERIFY(def.keepRunningOnQuit());

        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("[sessions]\nkeep_running_on_quit = false\n");
        f.close();
        Config custom(path);
        QVERIFY(!custom.keepRunningOnQuit());
    }

    void detachedExitRetainedAndReplayed() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 200, 10000, 64);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        QString sessionId;
        {
            DaemonPty first;
            QVERIFY(first.start(QStringLiteral("/bin/sh"),
                                {QStringLiteral("-c"), QStringLiteral("sleep 0.15; echo BYE_WHILE_DETACHED; exit 3")},
                                dir.path(), {}, 80, 24, 0, 0));
            sessionId = first.sessionId();
            // Detach before the child exits.
        }

        // Wait for the child to print and exit while detached.
        QTest::qWait(400);
        // Session must still be retained in the daemon awaiting reattach.
        QCOMPARE(server.sessionCount(), 1);

        // Reattach: must receive replay AND finished(3).
        DaemonPty second;
        QByteArray out;
        connect(&second, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
        QSignalSpy done(&second, &PtyBackend::finished);
        QVERIFY2(second.attach(sessionId, 80, 24, 0, 0), qPrintable(second.lastError()));
        QVERIFY(second.attachedExited());
        QVERIFY(done.wait(3000));
        QCOMPARE(done.first().first().toInt(), 3);
        QVERIFY2(out.contains("BYE_WHILE_DETACHED"), out.constData());
        QTRY_COMPARE_WITH_TIMEOUT(server.sessionCount(), 0, 2000);
    }

    void exitedRetentionTtlAllowsIdleExit() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-test-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        // Short TTL (250ms) and short idle timeout (200ms).
        TestDaemon server(sock, 200, 250, 64);
        QSignalSpy idle(server.server, &cortlandd::DaemonServer::idleTimeout);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        {
            DaemonPty client;
            QVERIFY(client.start(QStringLiteral("/bin/sh"),
                                 {QStringLiteral("-c"), QStringLiteral("sleep 0.1; echo DONE; exit 0")},
                                 dir.path(), {}, 80, 24, 0, 0));
        }
        // After child exits (~100ms) + TTL (250ms) + idle (200ms), daemon must idle-exit.
        QVERIFY(idle.wait(2500));
        QCOMPARE(server.sessionCount(), 0);
    }

    void clientEnvReplacesDaemonEnv() {
        // Locate built cortlandd binary next to build/tools/cortlandd.
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-env-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));

        // Start a real cortlandd process WITHOUT CORTLAND_CLIENT_ONLY_VAR,
        // and WITH CORTLAND_DAEMON_STALE_VAR.
        QProcess daemon;
        QProcessEnvironment daemonEnv = QProcessEnvironment::systemEnvironment();
        daemonEnv.remove(QStringLiteral("CORTLAND_CLIENT_ONLY_VAR"));
        daemonEnv.insert(QStringLiteral("CORTLAND_DAEMON_STALE_VAR"), QStringLiteral("stale-from-daemon"));
        daemon.setProcessEnvironment(daemonEnv);
        daemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--idle-timeout"), QStringLiteral("5000")});
        QVERIFY(daemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock), 3000);

        // Set client-only env var and unset the daemon's stale var in this client.
        qputenv("CORTLAND_CLIENT_ONLY_VAR", "fresh-from-gui");
        qunsetenv("CORTLAND_DAEMON_STALE_VAR");

        DaemonPty::setSocketPathOverride(sock);
        DaemonPty client;
        QByteArray out;
        connect(&client, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
        QSignalSpy done(&client, &PtyBackend::finished);
        QVERIFY2(client.start(QStringLiteral("/bin/sh"),
                              {QStringLiteral("-c"),
                               QStringLiteral("printf 'CLIENT=%s STALE=%s\\n' \"$CORTLAND_CLIENT_ONLY_VAR\" \"$CORTLAND_DAEMON_STALE_VAR\"")},
                              dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(client.lastError()));
        QVERIFY(done.wait(3000));
        qunsetenv("CORTLAND_CLIENT_ONLY_VAR");

        daemon.terminate();
        daemon.waitForFinished(3000);

        QVERIFY2(out.contains("CLIENT=fresh-from-gui"), out.constData());
        QVERIFY2(out.contains("STALE=\r") || out.contains("STALE=\n"), out.constData());
        QVERIFY2(!out.contains("stale-from-daemon"), out.constData());
    }

    void daemonSocketDerivation() {
        const QString defCtrl = QStringLiteral("/home/u/.config/cortland/cortland.sock");
        const QString runtime = QStringLiteral("/run/user/1000");

        // 1. Default control socket + unset CORTLAND_DAEMON_SOCKET -> default daemon socket.
        QCOMPARE(cortlandd::resolveSocketPath(defCtrl, {}, defCtrl, runtime),
                 QStringLiteral("/run/user/1000/cortland/cortlandd.sock"));

        // 2. Explicit CORTLAND_DAEMON_SOCKET always wins.
        QCOMPARE(cortlandd::resolveSocketPath(QStringLiteral("/run/user/1000/cortland-dev.sock"),
                                              QStringLiteral("/tmp/explicit.sock"), defCtrl, runtime),
                 QStringLiteral("/tmp/explicit.sock"));

        // 3. Non-default dev control socket -> sibling <stem>-cortlandd.sock.
        QCOMPARE(cortlandd::resolveSocketPath(QStringLiteral("/run/user/1000/cortland-dev.sock"),
                                              {}, defCtrl, runtime),
                 QStringLiteral("/run/user/1000/cortland-dev-cortlandd.sock"));

        // 4. --script control socket -> sibling cortland-cortlandd.sock in same temp dir.
        QCOMPARE(cortlandd::resolveSocketPath(QStringLiteral("/tmp/cortland-script-abc/cortland.sock"),
                                              {}, defCtrl, runtime),
                 QStringLiteral("/tmp/cortland-script-abc/cortland-cortlandd.sock"));

        // 5. Very long control socket path -> stays within AF_UNIX 108-byte limit (<= 107 bytes).
        const QString longPath = QStringLiteral("/tmp/") + QString(90, QLatin1Char('a')) + QStringLiteral("/dev.sock");
        const QString derived = cortlandd::resolveSocketPath(longPath, {}, defCtrl, runtime);
        QVERIFY2(QFile::encodeName(derived).size() <= cortlandd::kMaxUnixSocketPathBytes, qPrintable(derived));
        QVERIFY(derived != QStringLiteral("/run/user/1000/cortland/cortlandd.sock"));
    }

    void protocolVersion2AndMetadataRoundTrip() {
        QCOMPARE(cortlandd::kProtocolVersion, uint32_t(2));
        QVERIFY(!cortlandd::buildId().isEmpty());

        QTemporaryDir dir(QStringLiteral("/tmp/cd-meta-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        const DaemonProbeResult probe = DaemonPty::probeDaemon(sock);
        QVERIFY(probe.running);
        QCOMPARE(probe.protocolVersion, uint32_t(2));
        QCOMPARE(probe.buildId, cortlandd::buildId());
        QVERIFY(!probe.legacyV1);
        QVERIFY(!probe.buildMismatch);

        DaemonPty::setSocketPathOverride(sock);
        DaemonPty client;
        QJsonObject meta{
            {QStringLiteral("paneId"), QStringLiteral("pane-abc123")},
            {QStringLiteral("cwd"), dir.path()},
            {QStringLiteral("name"), QStringLiteral("build-worker")},
            {QStringLiteral("title"), QStringLiteral("Build Tab")},
            {QStringLiteral("command"), QStringLiteral("sleep 30")},
            {QStringLiteral("argv"), QJsonArray{QStringLiteral("sleep"), QStringLiteral("30")}},
            {QStringLiteral("sandbox"), true},
            {QStringLiteral("sandboxAllowNetwork"), false},
            {QStringLiteral("sandboxRoot"), dir.path()},
            {QStringLiteral("sandboxGitCommonDir"), dir.filePath(QStringLiteral(".git"))},
            {QStringLiteral("worktreeBranch"), QStringLiteral("feat/cortlandd")},
        };
        client.setSpawnMetadata(meta);
        QVERIFY(client.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                             dir.path(), {}, 80, 24, 0, 0));

        QJsonArray listed;
        QVERIFY(DaemonPty::listSessions(listed, sock));
        QCOMPARE(listed.size(), 1);
        const QJsonObject s = listed.first().toObject();
        QCOMPARE(s.value(QStringLiteral("sessionId")).toString(), client.sessionId());
        QCOMPARE(s.value(QStringLiteral("busy")).toBool(), true);
        const QJsonObject gotMeta = s.value(QStringLiteral("meta")).toObject();
        QCOMPARE(gotMeta.value(QStringLiteral("paneId")).toString(), QStringLiteral("pane-abc123"));
        QCOMPARE(gotMeta.value(QStringLiteral("name")).toString(), QStringLiteral("build-worker"));
        QCOMPARE(gotMeta.value(QStringLiteral("title")).toString(), QStringLiteral("Build Tab"));
        QCOMPARE(gotMeta.value(QStringLiteral("sandbox")).toBool(), true);
        QCOMPARE(gotMeta.value(QStringLiteral("sandboxAllowNetwork")).toBool(), false);
        QCOMPARE(gotMeta.value(QStringLiteral("sandboxRoot")).toString(), dir.path());
        QCOMPARE(gotMeta.value(QStringLiteral("sandboxGitCommonDir")).toString(), dir.filePath(QStringLiteral(".git")));
        QCOMPARE(gotMeta.value(QStringLiteral("worktreeBranch")).toString(), QStringLiteral("feat/cortlandd"));

        client.closeSession();
    }

    void reconcileBusyExitedAndCrashIdleOrphans() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-rec-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);

        QString idleSid, busySid, exitedSid;
        pid_t idlePid = 0, busyPid = 0;

        // 1. Idle bare shell left behind by a simulated crash (detached without closeSession).
        {
            DaemonPty idle;
            QByteArray out;
            connect(&idle, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            idle.setSpawnMetadata(QJsonObject{
                {QStringLiteral("paneId"), QStringLiteral("pane-idle")},
                {QStringLiteral("cwd"), dir.path()},
                {QStringLiteral("sandbox"), false},
            });
            QVERIFY(idle.start(QStringLiteral("/bin/bash"), {QStringLiteral("--norc"), QStringLiteral("--noprofile")},
                               dir.path(), {QStringLiteral("PS1=PROMPT> ")}, 80, 24, 0, 0));
            idleSid = idle.sessionId();
            idlePid = idle.pid();
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("PROMPT>"), 3000);
        }

        // 2. Busy interactive shell running a foreground command (detached).
        {
            DaemonPty busy;
            QByteArray out;
            connect(&busy, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            busy.setSpawnMetadata(QJsonObject{
                {QStringLiteral("paneId"), QStringLiteral("pane-busy-42")},
                {QStringLiteral("cwd"), dir.path()},
                {QStringLiteral("name"), QStringLiteral("loop-pane")},
                {QStringLiteral("sandbox"), false},
            });
            QVERIFY(busy.start(QStringLiteral("/bin/bash"), {QStringLiteral("--norc"), QStringLiteral("--noprofile")},
                               dir.path(), {QStringLiteral("PS1=PROMPT> ")}, 80, 24, 0, 0));
            busySid = busy.sessionId();
            busyPid = busy.pid();
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("PROMPT>"), 3000);
            busy.write("echo BUSY_REPLAY_OK; sleep 30\n");
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("BUSY_REPLAY_OK"), 3000);
            QTRY_VERIFY_WITH_TIMEOUT(ptyutil::isProcessBusy(busyPid, -1, false), 3000);
        }

        // 3. Command pane that exits while detached.
        {
            DaemonPty exiting;
            exiting.setSpawnMetadata(QJsonObject{
                {QStringLiteral("paneId"), QStringLiteral("pane-exited-99")},
                {QStringLiteral("cwd"), dir.path()},
                {QStringLiteral("command"), QStringLiteral("sleep 0.15; echo ORPHAN_BYE; exit 3")},
                {QStringLiteral("sandbox"), false},
            });
            QVERIFY(exiting.start(QStringLiteral("/bin/sh"),
                                  {QStringLiteral("-c"), QStringLiteral("sleep 0.15; echo ORPHAN_BYE; exit 3")},
                                  dir.path(), {}, 80, 24, 0, 0));
            exitedSid = exiting.sessionId();
        }

        // Wait for the third session to finish while detached.
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QJsonArray listed;
            if (!DaemonPty::listSessions(listed, sock)) return false;
            for (const QJsonValue& v : listed) {
                const QJsonObject o = v.toObject();
                if (o.value(QStringLiteral("sessionId")).toString() == exitedSid)
                    return o.value(QStringLiteral("exited")).toBool();
            }
            return false;
        }()), 3000);

        QVERIFY(processAlive(idlePid));
        QVERIFY(processAlive(busyPid));

        // Reconcile as on launch with restore_session = false (no claimed session ids).
        // Never auto-kill any session: idle bare shell, busy shell, and exited command
        // pane must ALL be reopened and none killed.
        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        const QVariantMap res = store.reconcileOrphanSessions({}, sock);
        QVERIFY(!res.contains(QStringLiteral("killed")));
        QCOMPARE(res.value(QStringLiteral("count")).toInt(), 3);
        QCOMPARE(res.value(QStringLiteral("notice")).toString(), QStringLiteral("3 sessions were reopened"));
        QVERIFY(processAlive(idlePid));
        QVERIFY(processAlive(busyPid));

        const QVariantList reopened = res.value(QStringLiteral("sessions")).toList();
        QCOMPARE(reopened.size(), 3);

        QVariantMap idleDesc, busyDesc, exitedDesc;
        for (const QVariant& item : reopened) {
            const QVariantMap m = item.toMap();
            if (m.value(QStringLiteral("sessionId")).toString() == idleSid) idleDesc = m;
            if (m.value(QStringLiteral("sessionId")).toString() == busySid) busyDesc = m;
            if (m.value(QStringLiteral("sessionId")).toString() == exitedSid) exitedDesc = m;
        }
        QCOMPARE(idleDesc.value(QStringLiteral("paneId")).toString(), QStringLiteral("pane-idle"));
        QCOMPARE(idleDesc.value(QStringLiteral("exited")).toBool(), false);
        QCOMPARE(busyDesc.value(QStringLiteral("paneId")).toString(), QStringLiteral("pane-busy-42"));
        QCOMPARE(busyDesc.value(QStringLiteral("name")).toString(), QStringLiteral("loop-pane"));
        QCOMPARE(busyDesc.value(QStringLiteral("exited")).toBool(), false);
        QCOMPARE(exitedDesc.value(QStringLiteral("paneId")).toString(), QStringLiteral("pane-exited-99"));
        QCOMPARE(exitedDesc.value(QStringLiteral("exited")).toBool(), true);
        QCOMPARE(exitedDesc.value(QStringLiteral("exitCode")).toInt(), 3);

        // Reattach busy session: same pid + replayed output.
        DaemonPty reattachedBusy;
        QByteArray busyOut;
        connect(&reattachedBusy, &PtyBackend::output, this, [&](const QByteArray& d) { busyOut += d; });
        QVERIFY(reattachedBusy.attach(busySid, 80, 24, 0, 0));
        QCOMPARE(reattachedBusy.pid(), busyPid);
        QVERIFY(!reattachedBusy.attachedExited());
        QTRY_VERIFY_WITH_TIMEOUT(busyOut.contains("BUSY_REPLAY_OK"), 3000);

        // Reattach exited session: attachedExited + replayed output + finished(3).
        DaemonPty reattachedExited;
        QByteArray exitedOut;
        connect(&reattachedExited, &PtyBackend::output, this, [&](const QByteArray& d) { exitedOut += d; });
        QSignalSpy done(&reattachedExited, &PtyBackend::finished);
        QVERIFY(reattachedExited.attach(exitedSid, 80, 24, 0, 0));
        QVERIFY(reattachedExited.attachedExited());
        QVERIFY(done.wait(3000));
        QCOMPARE(done.first().first().toInt(), 3);
        QVERIFY2(exitedOut.contains("ORPHAN_BYE"), exitedOut.constData());

        reattachedBusy.closeSession();
        QVERIFY(DaemonPty::killSession(idleSid, sock));
    }

    void restoreSessionClaimedSkipsDuplicatesAndNoticeCounts() {
        QCOMPARE(SessionStore::reopenedNoticeText(0), QString());
        QCOMPARE(SessionStore::reopenedNoticeText(1), QStringLiteral("1 session was reopened"));
        QCOMPARE(SessionStore::reopenedNoticeText(2), QStringLiteral("2 sessions were reopened"));

        QTemporaryDir dir(QStringLiteral("/tmp/cd-dup-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        QString sid1, sid2;
        {
            DaemonPty c1, c2;
            c1.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), QStringLiteral("p1")},
                                            {QStringLiteral("command"), QStringLiteral("sleep 30")}});
            c2.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), QStringLiteral("p2")},
                                            {QStringLiteral("command"), QStringLiteral("sleep 30")}});
            QVERIFY(c1.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                             dir.path(), {}, 80, 24, 0, 0));
            QVERIFY(c2.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                             dir.path(), {}, 80, 24, 0, 0));
            sid1 = c1.sessionId();
            sid2 = c2.sessionId();
        }

        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        // When restore_session claims sid1, only sid2 is reopened (no duplicate for sid1).
        const QVariantMap partial = store.reconcileOrphanSessions({sid1}, sock);
        QCOMPARE(partial.value(QStringLiteral("count")).toInt(), 1);
        QCOMPARE(partial.value(QStringLiteral("notice")).toString(), QStringLiteral("1 session was reopened"));
        QCOMPARE(partial.value(QStringLiteral("sessions")).toList().first().toMap().value(QStringLiteral("sessionId")).toString(),
                 sid2);

        // When restore_session claims both sid1 and sid2, nothing extra is reopened.
        const QVariantMap none = store.reconcileOrphanSessions({sid1, sid2}, sock);
        QCOMPARE(none.value(QStringLiteral("count")).toInt(), 0);
        QCOMPARE(none.value(QStringLiteral("notice")).toString(), QString());

        QVERIFY(DaemonPty::killAllSessions(sock));
    }

    void noMetadataSessionReopenedWithProcCwd() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-nometa-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString subDir = dir.filePath(QStringLiteral("sub"));
        QVERIFY(QDir().mkpath(subDir));
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        QString sid;
        {
            // Spawn without any metadata (simulates older client/daemon).
            DaemonPty client;
            QByteArray out;
            connect(&client, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            QVERIFY(client.start(QStringLiteral("/bin/sh"),
                                 {QStringLiteral("-c"), QStringLiteral("echo NO_META_OK; exec sleep 30")},
                                 subDir, {}, 80, 24, 0, 0));
            sid = client.sessionId();
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("NO_META_OK"), 3000);
        }

        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        const QVariantMap res = store.reconcileOrphanSessions({}, sock);
        QCOMPARE(res.value(QStringLiteral("count")).toInt(), 1);
        const QVariantMap desc = res.value(QStringLiteral("sessions")).toList().first().toMap();
        QCOMPARE(desc.value(QStringLiteral("sessionId")).toString(), sid);
        // No paneId in metadata -> empty so caller assigns a fresh pane id.
        QCOMPARE(desc.value(QStringLiteral("paneId")).toString(), QString());
        QCOMPARE(desc.value(QStringLiteral("cwd")).toString(), subDir);

        QVERIFY(DaemonPty::killAllSessions(sock));
    }

    void sandboxedBusyVsIdleDetection() {
        if (!Sandbox::available()) QSKIP("bwrap not installed");
        QProcess probe;
        probe.start(Sandbox::bwrapPath(),
                    {QStringLiteral("--ro-bind"), QStringLiteral("/"), QStringLiteral("/"),
                     QStringLiteral("--unshare-pid"), QStringLiteral("--"), QStringLiteral("/bin/true")});
        if (!probe.waitForFinished(3000) || probe.exitCode() != 0) QSKIP("bwrap user namespaces unavailable here");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-sbbusy-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString ws = dir.filePath(QStringLiteral("ws"));
        const QString home = dir.filePath(QStringLiteral("home"));
        QVERIFY(QDir().mkpath(ws));
        QVERIFY(QDir().mkpath(home));
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        Sandbox::Options opts;
        opts.homeDir = home;
        opts.workspaceRoot = ws;
        opts.workingDirectory = ws;
        opts.allowNetwork = false;
        opts.daemonSocketPath = sock;
        const QStringList bwrapArgs =
            Sandbox::buildArgs(QStringLiteral("/bin/bash"), {QStringLiteral("--norc"), QStringLiteral("--noprofile")}, opts);

        DaemonPty::setSocketPathOverride(sock);
        QString sid;
        pid_t bwrapPid = 0;
        {
            DaemonPty client;
            QByteArray out;
            connect(&client, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            client.setSpawnMetadata(QJsonObject{
                {QStringLiteral("paneId"), QStringLiteral("pane-sb-1")},
                {QStringLiteral("cwd"), ws},
                {QStringLiteral("sandbox"), true},
                {QStringLiteral("sandboxAllowNetwork"), false},
                {QStringLiteral("sandboxRoot"), ws},
                {QStringLiteral("sandboxGitCommonDir"), QString()},
            });
            QVERIFY2(client.start(Sandbox::bwrapPath(), bwrapArgs, ws, {QStringLiteral("PS1=SB_PROMPT> ")}, 80, 24, 0, 0),
                     qPrintable(client.lastError()));
            sid = client.sessionId();
            bwrapPid = client.pid();
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("SB_PROMPT>"), 5000);

            // At prompt inside bwrap: must be detected as IDLE (not busy).
            QVERIFY(!ptyutil::isProcessBusy(bwrapPid, -1, false));
            QJsonArray listed;
            QVERIFY(DaemonPty::listSessions(listed, sock));
            QCOMPARE(listed.size(), 1);
            QCOMPARE(listed.first().toObject().value(QStringLiteral("busy")).toBool(), false);

            // Start a foreground process inside bwrap: must be detected as BUSY.
            client.write("echo SB_BUSY; sleep 30\n");
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("SB_BUSY"), 3000);
            QTRY_VERIFY_WITH_TIMEOUT(ptyutil::isProcessBusy(bwrapPid, -1, false), 3000);

            QVERIFY(DaemonPty::listSessions(listed, sock));
            QCOMPARE(listed.first().toObject().value(QStringLiteral("busy")).toBool(), true);
        }

        // Detached busy sandboxed session must be reopened with its sandbox confine metadata.
        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        const QVariantMap res = store.reconcileOrphanSessions({}, sock);
        QCOMPARE(res.value(QStringLiteral("count")).toInt(), 1);
        const QVariantMap desc = res.value(QStringLiteral("sessions")).toList().first().toMap();
        QCOMPARE(desc.value(QStringLiteral("paneId")).toString(), QStringLiteral("pane-sb-1"));
        const QVariantMap sb = desc.value(QStringLiteral("sandbox")).toMap();
        QCOMPARE(sb.value(QStringLiteral("sandbox")).toBool(), true);
        QCOMPARE(sb.value(QStringLiteral("sandboxNetwork")).toBool(), false);
        QCOMPARE(sb.value(QStringLiteral("confine")).toMap().value(QStringLiteral("root")).toString(), ws);

        QVERIFY(DaemonPty::killAllSessions(sock));
    }

    void legacyV1DaemonNoticeAndNoKill() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-v1-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon fakeV1(sock, 30000);
        fakeV1.setProtocolVersionForTest(1);
        QVERIFY(fakeV1.listen());

        DaemonPty::setSocketPathOverride(sock);
        pid_t p1 = 0, p2 = 0;
        {
            DaemonPty c1, c2;
            c1.setProtocolVersionForTest(1);
            c2.setProtocolVersionForTest(1);
            QVERIFY(c1.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                             dir.path(), {}, 80, 24, 0, 0));
            QVERIFY(c2.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                             dir.path(), {}, 80, 24, 0, 0));
            p1 = c1.pid();
            p2 = c2.pid();
        }
        QVERIFY(processAlive(p1));
        QVERIFY(processAlive(p2));

        // v2 probe detects legacy v1 and counts its 2 sessions without killing them.
        const DaemonProbeResult probe = DaemonPty::probeDaemon(sock);
        QVERIFY(probe.running);
        QCOMPARE(probe.protocolVersion, uint32_t(1));
        QVERIFY(probe.legacyV1);
        QCOMPARE(probe.legacySessionCount, 2);

        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        const QVariantMap startup = store.checkDaemonOnStartup(sock);
        QCOMPARE(startup.value(QStringLiteral("legacyDaemon")).toBool(), true);
        QCOMPARE(startup.value(QStringLiteral("legacySessionCount")).toInt(), 2);
        const QString notice = startup.value(QStringLiteral("notice")).toString();
        QVERIFY2(notice.contains(QStringLiteral("2 sessions")), qPrintable(notice));
        QVERIFY2(notice.contains(QStringLiteral("pkill -x cortlandd")), qPrintable(notice));

        // v2 DaemonPty reports legacyDaemon() (not versionMismatch) so TerminalView falls back to Pty.
        DaemonPty v2Client;
        QVERIFY(!v2Client.start(QStringLiteral("/bin/sh"), {}, dir.path(), {}, 80, 24, 0, 0));
        QVERIFY(v2Client.legacyDaemon());
        QVERIFY(!v2Client.versionMismatch());

        // Legacy sessions must still be alive and untouched!
        QVERIFY(processAlive(p1));
        QVERIFY(processAlive(p2));
        QCOMPARE(fakeV1.sessionCount(), 2);
    }

    void liveUpgradeHandoffBuildIdMismatch() {
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-handoff-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        qputenv("CORTLAND_DAEMON_BIN", bin.toUtf8());
        const auto cleanupEnv = qScopeGuard([&] {
            qunsetenv("CORTLAND_DAEMON_BUILD_ID");
            qunsetenv("CORTLAND_DAEMON_BIN");
            DaemonPty::killAllSessions(sock);
        });

        // 1. Launch old cortlandd with build id "test-old".
        QProcess oldDaemon;
        QProcessEnvironment oldEnv = QProcessEnvironment::systemEnvironment();
        oldEnv.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("test-old"));
        oldDaemon.setProcessEnvironment(oldEnv);
        oldDaemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
        QVERIFY(oldDaemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock), 3000);
        const qint64 oldDaemonPid = oldDaemon.processId();

        // 2. Spawn a live session + an exited session on the old daemon.
        qputenv("CORTLAND_DAEMON_BUILD_ID", "test-old");
        DaemonPty::setSocketPathOverride(sock);
        QString liveSid, exitedSid;
        pid_t livePid = 0;
        {
            DaemonPty live;
            QByteArray out;
            connect(&live, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            live.setSpawnMetadata(QJsonObject{
                {QStringLiteral("paneId"), QStringLiteral("pane-live-ho")},
                {QStringLiteral("name"), QStringLiteral("agent-alpha")},
                {QStringLiteral("cwd"), dir.path()},
            });
            QVERIFY2(live.start(QStringLiteral("/bin/sh"),
                                {QStringLiteral("-c"), QStringLiteral("echo HANDOFF_LIVE_OK; exec sleep 30")},
                                dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(live.lastError()));
            liveSid = live.sessionId();
            livePid = live.pid();
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("HANDOFF_LIVE_OK"), 3000);

            DaemonPty exiting;
            exiting.setSpawnMetadata(QJsonObject{
                {QStringLiteral("paneId"), QStringLiteral("pane-exit-ho")},
                {QStringLiteral("cwd"), dir.path()},
            });
            QVERIFY2(exiting.start(QStringLiteral("/bin/sh"),
                                   {QStringLiteral("-c"), QStringLiteral("sleep 0.1; echo HANDOFF_EXIT_OK; exit 7")},
                                   dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(exiting.lastError()));
            exitedSid = exiting.sessionId();
        }

        // Wait for the second session to exit while detached.
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            QJsonArray listed;
            if (!DaemonPty::listSessions(listed, sock)) return false;
            for (const QJsonValue& v : listed) {
                const QJsonObject o = v.toObject();
                if (o.value(QStringLiteral("sessionId")).toString() == exitedSid)
                    return o.value(QStringLiteral("exited")).toBool();
            }
            return false;
        }()), 3000);

        QVERIFY(processAlive(livePid));

        // 3. Switch our build id to "test-new" and trigger startup check -> --takeover!
        qputenv("CORTLAND_DAEMON_BUILD_ID", "test-new");
        DaemonPty::setAutoStartEnabled(true);
        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        const QVariantMap startup = store.checkDaemonOnStartup(sock);
        QCOMPARE(startup.value(QStringLiteral("upgraded")).toBool(), true);

        // Old daemon must exit cleanly.
        QVERIFY2(oldDaemon.waitForFinished(5000), "old cortlandd did not exit after handoff");
        QCOMPARE(oldDaemon.exitCode(), 0);
        QVERIFY(!processAlive(pid_t(oldDaemonPid)));

        // New daemon answers with "test-new" build id and still hosts both sessions.
        const DaemonProbeResult after = DaemonPty::probeDaemon(sock);
        QVERIFY(after.running);
        QCOMPARE(after.buildId, QStringLiteral("test-new"));
        QVERIFY(!after.buildMismatch);
        QVERIFY(processAlive(livePid));

        QJsonArray listed;
        QVERIFY(DaemonPty::listSessions(listed, sock));
        QCOMPARE(listed.size(), 2);
        QJsonObject liveObj, exitedObj;
        for (const QJsonValue& v : listed) {
            const QJsonObject o = v.toObject();
            if (o.value(QStringLiteral("sessionId")).toString() == liveSid) liveObj = o;
            if (o.value(QStringLiteral("sessionId")).toString() == exitedSid) exitedObj = o;
        }
        QCOMPARE(pid_t(liveObj.value(QStringLiteral("pid")).toInteger()), livePid);
        QCOMPARE(liveObj.value(QStringLiteral("meta")).toObject().value(QStringLiteral("paneId")).toString(),
                 QStringLiteral("pane-live-ho"));
        QCOMPARE(liveObj.value(QStringLiteral("meta")).toObject().value(QStringLiteral("name")).toString(),
                 QStringLiteral("agent-alpha"));
        QCOMPARE(exitedObj.value(QStringLiteral("exited")).toBool(), true);
        QCOMPARE(exitedObj.value(QStringLiteral("exitCode")).toInt(), 7);

        // Reattach live session: same pid + replay intact.
        DaemonPty reLive;
        QByteArray liveReplay;
        connect(&reLive, &PtyBackend::output, this, [&](const QByteArray& d) { liveReplay += d; });
        QVERIFY2(reLive.attach(liveSid, 80, 24, 0, 0), qPrintable(reLive.lastError()));
        QCOMPARE(reLive.pid(), livePid);
        QTRY_VERIFY_WITH_TIMEOUT(liveReplay.contains("HANDOFF_LIVE_OK"), 3000);
        reLive.closeSession();

        // Reattach exited session: replay + exit code 7 intact.
        DaemonPty reExit;
        QByteArray exitReplay;
        connect(&reExit, &PtyBackend::output, this, [&](const QByteArray& d) { exitReplay += d; });
        QSignalSpy doneSpy(&reExit, &PtyBackend::finished);
        QVERIFY2(reExit.attach(exitedSid, 80, 24, 0, 0), qPrintable(reExit.lastError()));
        QVERIFY(reExit.attachedExited());
        QVERIFY(doneSpy.wait(3000));
        QCOMPARE(doneSpy.first().first().toInt(), 7);
        QVERIFY2(exitReplay.contains("HANDOFF_EXIT_OK"), exitReplay.constData());
    }

    // A sandboxed session (real bwrap, --die-with-parent) handed over in a
    // live-upgrade takeover keeps running: bwrap's parent is the session's
    // sandbox parent, not the old daemon, so the old daemon's exit kills
    // nothing, and output written after the takeover reaches the new daemon.
    void sandboxedSessionSurvivesTakeover() {
        if (const QString why = bwrapUnusable(); !why.isEmpty()) QSKIP(qPrintable(why));
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-sbho-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        const QString ws = dir.filePath(QStringLiteral("ws"));
        const QString home = dir.filePath(QStringLiteral("home"));
        QVERIFY(QDir().mkpath(ws));
        QVERIFY(QDir().mkpath(home));
        qputenv("CORTLAND_DAEMON_BIN", bin.toUtf8());
        QList<pid_t> sandbox;
        QProcess oldDaemon;
        pid_t newDaemon = 0;
        const auto cleanup = qScopeGuard([&] {
            DaemonPty::killAllSessions(sock);
            for (const pid_t pid : sandbox) ::kill(pid, SIGKILL);
            if (oldDaemon.state() != QProcess::NotRunning) {
                oldDaemon.kill();
                oldDaemon.waitForFinished(3000);
            }
            // The takeover's daemon runs detached, with no idle timeout.
            if (newDaemon > 0 && newDaemon != pid_t(oldDaemon.processId())) ::kill(newDaemon, SIGTERM);
            qunsetenv("CORTLAND_DAEMON_BUILD_ID");
            qunsetenv("CORTLAND_DAEMON_BIN");
        });

        QProcessEnvironment oldEnv = QProcessEnvironment::systemEnvironment();
        oldEnv.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("sb-old"));
        oldDaemon.setProcessEnvironment(oldEnv);
        oldDaemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--idle-timeout"), QStringLiteral("10000"),
                              QStringLiteral("--no-control-socket")});
        QVERIFY(oldDaemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock), 3000);

        Sandbox::Options opts;
        opts.homeDir = home;
        opts.workspaceRoot = ws;
        opts.workingDirectory = ws;
        opts.allowNetwork = false;
        opts.daemonSocketPath = sock;
        const QStringList bwrapArgs = Sandbox::buildArgs(
            QStringLiteral("/bin/sh"),
            {QStringLiteral("-c"), QStringLiteral("echo SB_READY; while read l; do echo \"SB_GOT:$l\"; done")}, opts);
        QVERIFY(bwrapArgs.contains(QStringLiteral("--die-with-parent")));

        qputenv("CORTLAND_DAEMON_BUILD_ID", "sb-old");
        DaemonPty::setSocketPathOverride(sock);
        QString sid;
        pid_t root = 0;
        pid_t shell = 0;
        {
            DaemonPty live;
            QByteArray out;
            connect(&live, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            live.setSpawnMetadata(QJsonObject{
                {QStringLiteral("paneId"), QStringLiteral("pane-sb-ho")},
                {QStringLiteral("cwd"), ws},
                {QStringLiteral("sandbox"), true},
                {QStringLiteral("sandboxRoot"), ws},
            });
            QVERIFY2(live.start(Sandbox::bwrapPath(), bwrapArgs, ws, {}, 80, 24, 0, 0), qPrintable(live.lastError()));
            sid = live.sessionId();
            root = live.pid();
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("SB_READY"), 5000);
        }

        // The session's root is the sandbox parent, with bwrap its child; the
        // shell runs inside, in its own pid namespace.
        QVERIFY(ptyutil::isSandboxParent(root));
        QCOMPARE(procText(root, "comm").trimmed(), QByteArray("sandbox-parent"));
        shell = ptyutil::shellPidForRoot(root);
        QVERIFY(shell > 0);
        QCOMPARE(procText(shell, "comm").trimmed(), QByteArray("sh"));
        sandbox = processTree(root);
        QVERIFY2(sandbox.size() >= 4, qPrintable(QString::number(sandbox.size())));  // parent, bwrap, its init, sh
        const pid_t bwrap = sandbox.at(1);
        QCOMPARE(procText(bwrap, "comm").trimmed(), QByteArray("bwrap"));
        const QByteArray ns = pidNamespace(shell);
        QVERIFY(!ns.isEmpty());
        QVERIFY(ns != pidNamespace(::getpid()));

        // Take over to a new build: the old daemon hands the session over and exits.
        qputenv("CORTLAND_DAEMON_BUILD_ID", "sb-new");
        DaemonPty::setAutoStartEnabled(true);
        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        QCOMPARE(store.checkDaemonOnStartup(sock).value(QStringLiteral("upgraded")).toBool(), true);
        QVERIFY2(oldDaemon.waitForFinished(5000), "old cortlandd did not exit after handoff");
        QCOMPARE(oldDaemon.exitCode(), 0);
        QCOMPARE(DaemonPty::probeDaemon(sock).buildId, QStringLiteral("sb-new"));
        newDaemon = daemonPidAt(sock);
        QVERIFY(newDaemon > 0);

        // --die-with-parent would act right away; give it time to, then check
        // that every process in the sandbox still runs.
        QTest::qWait(500);
        for (const pid_t pid : sandbox) QVERIFY2(!processEnded(pid), qPrintable(QString::number(pid)));
        QCOMPARE(livePidsInNamespace(ns).size(), sandbox.size() - 2);  // all but the parent and outer bwrap
        QCOMPARE(QByteArray(procText(bwrap, "stat")).split(' ').value(3).toInt(), int(root));  // same parent

        // The new daemon hosts it, and what it prints now reaches the new daemon.
        DaemonPty again;
        QByteArray after;
        connect(&again, &PtyBackend::output, this, [&](const QByteArray& d) { after += d; });
        QVERIFY2(again.attach(sid, 80, 24, 0, 0), qPrintable(again.lastError()));
        QCOMPARE(again.pid(), root);
        again.write(QByteArray("after-takeover\n"));
        QTRY_VERIFY_WITH_TIMEOUT(after.contains("SB_GOT:after-takeover"), 5000);
        for (const pid_t pid : sandbox) QVERIFY(!processEnded(pid));

        again.closeSession();
        QTRY_VERIFY_WITH_TIMEOUT(livePidsInNamespace(ns).isEmpty(), 5000);
    }

    // cortlandd killed outright (no handoff): the pty hangs up, the sandbox
    // parent exits, and --die-with-parent takes the whole sandbox down, even
    // processes that ignore SIGHUP or left the session with setsid. Nothing
    // in its pid namespace is left running.
    void sandboxedSessionDiesWithKilledDaemon() {
        if (const QString why = bwrapUnusable(); !why.isEmpty()) QSKIP(qPrintable(why));
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");
        if (QStandardPaths::findExecutable(QStringLiteral("setsid")).isEmpty()) QSKIP("setsid not installed");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-sbkill-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        const QString ws = dir.filePath(QStringLiteral("ws"));
        const QString home = dir.filePath(QStringLiteral("home"));
        QVERIFY(QDir().mkpath(ws));
        QVERIFY(QDir().mkpath(home));
        QList<pid_t> sandbox;
        QProcess daemon;
        const auto cleanup = qScopeGuard([&] {
            for (const pid_t pid : sandbox) ::kill(pid, SIGKILL);
            if (daemon.state() != QProcess::NotRunning) {
                daemon.kill();
                daemon.waitForFinished(3000);
            }
            qunsetenv("CORTLAND_DAEMON_BUILD_ID");
        });

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("sb-kill"));
        daemon.setProcessEnvironment(env);
        daemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--idle-timeout"), QStringLiteral("30000"),
                           QStringLiteral("--no-control-socket")});
        QVERIFY(daemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock), 3000);

        Sandbox::Options opts;
        opts.homeDir = home;
        opts.workspaceRoot = ws;
        opts.workingDirectory = ws;
        opts.allowNetwork = false;
        opts.daemonSocketPath = sock;
        // Deaf to the hangup, inside and out of the terminal's session.
        const QString script = QStringLiteral(
            "trap '' HUP; setsid sh -c 'exec sleep 301' & sleep 302 & echo SB_READY; while :; do sleep 1; done");
        const QStringList bwrapArgs =
            Sandbox::buildArgs(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), script}, opts);

        qputenv("CORTLAND_DAEMON_BUILD_ID", "sb-kill");
        DaemonPty::setSocketPathOverride(sock);
        pid_t root = 0;
        {
            DaemonPty live;
            QByteArray out;
            connect(&live, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            live.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), QStringLiteral("pane-sb-kill")},
                                              {QStringLiteral("cwd"), ws}});
            QVERIFY2(live.start(Sandbox::bwrapPath(), bwrapArgs, ws, {}, 80, 24, 0, 0), qPrintable(live.lastError()));
            root = live.pid();
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("SB_READY"), 5000);
        }
        QVERIFY(ptyutil::isSandboxParent(root));
        const auto hasSleeps = [&] {
            int n = 0;
            for (const pid_t pid : processTree(root)) {
                const QByteArray cmd = procText(pid, "cmdline");
                if (cmd == QByteArray("sleep\0" "301\0", 10) || cmd == QByteArray("sleep\0" "302\0", 10)) ++n;
            }
            return n;
        };
        QTRY_COMPARE_WITH_TIMEOUT(hasSleeps(), 2, 5000);
        sandbox = processTree(root);
        const QByteArray ns = pidNamespace(ptyutil::shellPidForRoot(root));
        QVERIFY(!ns.isEmpty());
        QVERIFY(ns != pidNamespace(::getpid()));
        QVERIFY(livePidsInNamespace(ns).size() >= 4);  // bwrap's init, sh, both sleeps

        daemon.kill();  // SIGKILL: no handoff, no cleanup
        QVERIFY(daemon.waitForFinished(3000));

        QTRY_VERIFY_WITH_TIMEOUT(std::all_of(sandbox.cbegin(), sandbox.cend(), processEnded), 5000);
        QVERIFY(livePidsInNamespace(ns).isEmpty());
    }

    void failedHandoffLeavesOldDaemonServing() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-failho-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock, 30000);
        QVERIFY(server.listen());

        DaemonPty::setSocketPathOverride(sock);
        QString sid;
        pid_t childPid = 0;
        {
            DaemonPty c;
            QByteArray out;
            connect(&c, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
            QVERIFY(c.start(QStringLiteral("/bin/sh"),
                            {QStringLiteral("-c"), QStringLiteral("echo SURVIVES_FAIL_HO; exec sleep 30")},
                            dir.path(), {}, 80, 24, 0, 0));
            sid = c.sessionId();
            childPid = c.pid();
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("SURVIVES_FAIL_HO"), 3000);
        }

        // Simulate a new daemon that starts handoff, receives HandoffBegin + HandoffSession + fds,
        // and then crashes/disconnects BEFORE sending HandoffCommit.
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        QVERIFY(fd >= 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const QByteArray enc = QFile::encodeName(sock);
        std::memcpy(addr.sun_path, enc.constData(), size_t(enc.size()));
        QCOMPARE(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);

        const QByteArray hello = cortlandd::encodeHello(cortlandd::kProtocolVersion);
        QVERIFY(cortlandd::writeAllFd(fd, hello.constData(), hello.size(), 2000));
        cortlandd::Frame ack;
        QVERIFY(cortlandd::readFrameExactFd(fd, ack, 2000));
        QCOMPARE(ack.type, cortlandd::FrameType::HelloAck);

        const QByteArray req =
            cortlandd::encodeJsonFrame(cortlandd::FrameType::HandoffRequest, {{QStringLiteral("buildId"), QStringLiteral("crasher")}});
        QVERIFY(cortlandd::writeAllFd(fd, req.constData(), req.size(), 2000));

        cortlandd::Frame begin;
        QVERIFY(cortlandd::readFrameExactFd(fd, begin, 3000));
        QCOMPARE(begin.type, cortlandd::FrameType::HandoffBegin);

        cortlandd::Frame sess;
        QVERIFY(cortlandd::readFrameExactFd(fd, sess, 3000));
        QCOMPARE(sess.type, cortlandd::FrameType::HandoffSession);
        const int fdCount = QJsonDocument::fromJson(sess.payload).object().value(QStringLiteral("fdCount")).toInt();
        if (fdCount > 0) {
            int fds[4] = {-1, -1, -1, -1};
            QVERIFY(cortlandd::recvFds(fd, fds, fdCount, 3000));
            for (int i = 0; i < fdCount; ++i)
                if (fds[i] >= 0) ::close(fds[i]);
        }
        // Crash/disconnect midway without sending HandoffCommit!
        ::close(fd);

        // Old daemon must keep the session and continue serving.
        QTRY_VERIFY_WITH_TIMEOUT(server.sessionCount() == 1, 2000);
        QVERIFY(processAlive(childPid));

        QJsonArray listed;
        QVERIFY(DaemonPty::listSessions(listed, sock));
        QCOMPARE(listed.size(), 1);
        QCOMPARE(listed.first().toObject().value(QStringLiteral("sessionId")).toString(), sid);

        DaemonPty reattached;
        QByteArray out;
        connect(&reattached, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
        QVERIFY2(reattached.attach(sid, 80, 24, 0, 0), qPrintable(reattached.lastError()));
        QCOMPARE(reattached.pid(), childPid);
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("SURVIVES_FAIL_HO"), 3000);
        reattached.closeSession();
    }

    void clientReconnectsAfterDaemonSwap() {
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-reconn-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        const auto cleanup = qScopeGuard([&] {
            qunsetenv("CORTLAND_DAEMON_BUILD_ID");
            DaemonPty::killAllSessions(sock);
        });

        QProcess oldDaemon;
        QProcessEnvironment oldEnv = QProcessEnvironment::systemEnvironment();
        oldEnv.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("swap-old"));
        oldDaemon.setProcessEnvironment(oldEnv);
        oldDaemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
        QVERIFY(oldDaemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock), 3000);

        qputenv("CORTLAND_DAEMON_BUILD_ID", "swap-old");
        DaemonPty::setSocketPathOverride(sock);
        DaemonPty client;
        QByteArray out;
        connect(&client, &PtyBackend::output, this, [&](const QByteArray& d) { out += d; });
        QSignalSpy finishedSpy(&client, &PtyBackend::finished);
        QVERIFY2(client.start(QStringLiteral("/bin/bash"), {QStringLiteral("--norc"), QStringLiteral("--noprofile")},
                              dir.path(), {QStringLiteral("PS1=SWAP> ")}, 80, 24, 0, 0),
                 qPrintable(client.lastError()));
        const pid_t childPid = client.pid();
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("SWAP>"), 3000);

        // Swap the daemon underneath the live attached client!
        QProcess newDaemon;
        QProcessEnvironment newEnv = QProcessEnvironment::systemEnvironment();
        newEnv.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("swap-new"));
        newDaemon.setProcessEnvironment(newEnv);
        newDaemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--idle-timeout"),
                              QStringLiteral("10000"), QStringLiteral("--takeover")});
        QVERIFY(newDaemon.waitForStarted(3000));
        QVERIFY2(oldDaemon.waitForFinished(5000), "old daemon did not exit during swap");
        QCOMPARE(oldDaemon.exitCode(), 0);

        // Wait for the client to transparently reconnect (no finished(-1)!).
        QTRY_VERIFY_WITH_TIMEOUT(!client.reconnecting(), 5000);
        QCOMPARE(finishedSpy.count(), 0);
        QVERIFY(processAlive(childPid));

        // I/O must still work through the new daemon.
        client.write("echo AFTER_SWAP_OK\n");
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("AFTER_SWAP_OK"), 3000);
        QCOMPARE(finishedSpy.count(), 0);

        client.closeSession();
        newDaemon.terminate();
        newDaemon.waitForFinished(3000);
    }

    // Closing a pane ends the program in front of its shell, even one that
    // ignores the hangup; cortlandd ignoring hangups itself isn't inherited.
    void endingASessionEndsItsForegroundProgram_data() {
        QTest::addColumn<QString>("trap");
        QTest::newRow("plain") << QString();
        QTest::newRow("ignores hangup") << QStringLiteral("trap '' HUP; ");
    }
    void endingASessionEndsItsForegroundProgram() {
        QFETCH(QString, trap);
        QTemporaryDir dir(QStringLiteral("/tmp/cd-end-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        const QString bin = findBuiltCortlanddBin();
        if (bin.isEmpty()) QSKIP("cortlandd not built");
        QProcess daemon;
        daemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--control-socket"),
                           dir.filePath(QStringLiteral("c.sock"))});
        QVERIFY(daemon.waitForStarted(3000));
        const auto done = qScopeGuard([&] {
            DaemonPty::setSocketPathOverride({});
            daemon.terminate();
            daemon.waitForFinished(3000);
        });
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock), 5000);
        DaemonPty::setSocketPathOverride(sock);
        // An interactive shell gives the program a process group of its own.
        DaemonPty client;
        QVERIFY(client.start(QStringLiteral("/bin/bash"), {QStringLiteral("--norc"), QStringLiteral("-i")}, dir.path(), {},
                             80, 24, 0, 0));
        const QString pidFile = dir.filePath(QStringLiteral("pid"));
        client.write(QStringLiteral("sh -c \"%1echo \\$\\$ > %2; while :; do sleep 0.1; done\"\n").arg(trap, pidFile).toUtf8());
        pid_t pid = 0;
        QTRY_VERIFY_WITH_TIMEOUT([&] {
            QFile f(pidFile);
            if (f.open(QIODevice::ReadOnly)) pid = f.readAll().trimmed().toInt();
            return pid > 0;
        }(), 5000);
        QVERIFY(QFileInfo::exists(QStringLiteral("/proc/%1").arg(pid)));
        QVERIFY(DaemonPty::killAllSessions(sock));
        QTRY_VERIFY_WITH_TIMEOUT(processEnded(pid), 6000);
    }

    void quitPromptTextFormatting() {
        const auto text = [](const QVariantMap& m) { return SessionStore::quitPromptText(m); };
        QCOMPARE(text({}), QString());
        QCOMPARE(text({{"working", 1}}), QStringLiteral("1 agent is working."));
        QCOMPARE(text({{"idle", 3}}), QStringLiteral("3 agents are idle."));
        QCOMPARE(text({{"working", 2}, {"idle", 1}}), QStringLiteral("2 agents are working, and 1 is idle."));
        QCOMPARE(text({{"working", 1}, {"idle", 2}, {"headless", 1}}),
                 QStringLiteral("1 agent is working, and 2 are idle. 1 runs in the background, with no pane."));
        QCOMPARE(text({{"needsYou", 1}}), QStringLiteral("1 agent needs you."));
        QCOMPARE(text({{"needsYou", 2}, {"idle", 1}}), QStringLiteral("2 agents need you, and 1 is idle."));
        QCOMPARE(text({{"needsYou", 1}, {"working", 2}, {"idle", 1}}),
                 QStringLiteral("1 agent needs you, 2 are working, and 1 is idle."));
        QCOMPARE(text({{"programs", QStringList{"npm", "vim"}}}), QStringLiteral("Still running: npm, vim."));
        QCOMPARE(text({{"idle", 1}, {"programs", QStringList{"npm"}}, {"otherWindows", true}}),
                 QStringLiteral("1 agent is idle. Also running: npm. Ending sessions ends them in your other windows too."));
        QCOMPARE(text({{"local", QStringList{"vim"}}, {"otherWindows", true}}), QStringLiteral("Quitting will stop vim."));
        QCOMPARE(text({{"working", 1}, {"unsaved", QStringList{"notes.md"}}}),
                 QStringLiteral("1 agent is working. Unsaved changes to notes.md will be lost."));
    }

    // --- Milestone 2 (Step 2a) tests -----------------------------------------

    static QJsonObject sendIpcSync(const QString& sockPath, const QJsonObject& req, int timeoutMs = 3000) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return {};
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const QByteArray enc = QFile::encodeName(sockPath);
        if (enc.size() >= qsizetype(sizeof(addr.sun_path))) {
            ::close(fd);
            return {};
        }
        std::memcpy(addr.sun_path, enc.constData(), size_t(enc.size()));
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            return {};
        }
        const QByteArray line = QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n';
        if (!cortlandd::writeAllFd(fd, line.constData(), line.size(), timeoutMs)) {
            ::close(fd);
            return {};
        }
        ::shutdown(fd, SHUT_WR);
        QByteArray buf;
        QElapsedTimer timer;
        timer.start();
        while (!buf.contains('\n')) {
            const int left = timeoutMs - int(timer.elapsed());
            if (left <= 0) break;
            pollfd p{fd, POLLIN, 0};
            const int rc = ::poll(&p, 1, left);
            if (rc < 0 && errno == EINTR) continue;  // a SIGCHLD: the daemon shares this process
            if (rc <= 0) break;
            char tmp[4096];
            const ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
            if (n > 0) buf.append(tmp, n);
            else break;
        }
        ::close(fd);
        const qsizetype nl = buf.indexOf('\n');
        return QJsonDocument::fromJson(nl >= 0 ? buf.left(nl) : buf).object();
    }

    void statusSurvivesWindowDetachAndReattach() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-state-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock, cfgPath);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        DaemonPty::setSocketPathOverride(sock);
        const QString paneId = QStringLiteral("11111111-2222-4333-8444-555555555555");
        QString sid;

        // Window 1: attach control channel, spawn session, receive hook status, then detach!
        {
            DaemonControlClient win1;
            QVERIFY2(win1.attach(sock, ctrlSock, false, 2000), qPrintable(win1.lastError()));
            QVERIFY(win1.isAttached());

            QSignalSpy eventSpy(&win1, &DaemonControlClient::stateEvent);

            DaemonPty pty1;
            pty1.setSpawnMetadata({{QStringLiteral("paneId"), paneId},
                                   {QStringLiteral("tabId"), QStringLiteral("aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee")},
                                   {QStringLiteral("title"), QStringLiteral("repo (main)")}});
            QVERIFY2(pty1.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                                dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty1.lastError()));
            sid = pty1.sessionId();

            const QJsonObject rep = sendIpcSync(ctrlSock, {
                {QStringLiteral("action"), QStringLiteral("agent_status")},
                {QStringLiteral("pane_id"), paneId},
                {QStringLiteral("status"), QStringLiteral("ready")},
                {QStringLiteral("protocol_version"), 2},
            });
            QVERIFY(rep.value(QStringLiteral("ok")).toBool());

            // Live StateEvent pushed to Window 1.
            QTRY_VERIFY_WITH_TIMEOUT(eventSpy.count() >= 1, 2000);
            const QJsonObject ev = eventSpy.last().first().toJsonObject();
            QCOMPARE(ev.value(QStringLiteral("kind")).toString(), QStringLiteral("agent_state"));
            QCOMPARE(ev.value(QStringLiteral("paneId")).toString(), paneId);
            QCOMPARE(ev.value(QStringLiteral("agentState")).toObject().value(QStringLiteral("state")).toString(),
                     QStringLiteral("ready"));

            // Window 1 closes (both DaemonPty and DaemonControlClient detach without killing session).
            win1.detach();
        }

        // While NO window is attached, a new hook arrives and flips the state to working.
        {
            const QJsonObject rep = sendIpcSync(ctrlSock, {
                {QStringLiteral("action"), QStringLiteral("agent_status")},
                {QStringLiteral("pane_id"), paneId},
                {QStringLiteral("status"), QStringLiteral("busy")},
                {QStringLiteral("protocol_version"), 2},
            });
            QVERIFY(rep.value(QStringLiteral("ok")).toBool());
        }

        // Window 2 reopens: reattaches control channel + DaemonPty and sees "working" IMMEDIATELY!
        {
            DaemonControlClient win2;
            QVERIFY2(win2.attach(sock, ctrlSock, false, 2000), qPrintable(win2.lastError()));
            const QJsonObject snapSess =
                win2.snapshot().value(QStringLiteral("sessions")).toObject().value(sid).toObject();
            QCOMPARE(snapSess.value(QStringLiteral("state")).toString(), QStringLiteral("working"));
            QCOMPARE(snapSess.value(QStringLiteral("hookAuthoritative")).toBool(), true);

            DaemonPty pty2;
            QVERIFY2(pty2.attach(sid, 80, 24, 0, 0), qPrintable(pty2.lastError()));
            const QJsonObject attState = pty2.attachedAgentState();
            QCOMPARE(attState.value(QStringLiteral("state")).toString(), QStringLiteral("working"));
            QCOMPARE(attState.value(QStringLiteral("hookAuthoritative")).toBool(), true);
            QVERIFY(attState.value(QStringLiteral("changedAtMs")).toInteger(0) > 0);

            pty2.closeSession();
            win2.detach();
        }
    }

    void cortlandCtlWorksWithNoWindowAttached() {
        const QString ctlBin =
            QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-headless-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[approval]\nmode = \"ask\"\n");
        }

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock, cfgPath);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        const QString paneId = QStringLiteral("22222222-3333-4444-8555-666666666666");
        QString sid;
        // Spawn a session and immediately detach — NO window attached at all.
        {
            DaemonPty pty;
            pty.setSpawnMetadata({{QStringLiteral("paneId"), paneId},
                                  {QStringLiteral("tabId"), QStringLiteral("bbbbbbbb-cccc-4ddd-8eee-ffffffffffff")},
                                  {QStringLiteral("title"), QStringLiteral("headless-repo")}});
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                               dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            sid = pty.sessionId();
        }

        // Report agent status via control socket with no window open.
        QVERIFY(sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("agent_status")},
                                       {QStringLiteral("pane_id"), paneId},
                                       {QStringLiteral("status"), QStringLiteral("busy")},
                                       {QStringLiteral("protocol_version"), 2}})
                    .value(QStringLiteral("ok"))
                    .toBool());

        // Park a show_diff approval asynchronously (stays open until approved).
        const int diffFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        QVERIFY(diffFd >= 0);
        auto closeDiffFd = qScopeGuard([&] {
            if (diffFd >= 0) ::close(diffFd);
        });
        {
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            const QByteArray enc = QFile::encodeName(ctrlSock);
            std::memcpy(addr.sun_path, enc.constData(), size_t(enc.size()));
            QCOMPARE(::connect(diffFd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
            const QString targetFile = dir.filePath(QStringLiteral("hello.txt"));
            const QByteArray line = QJsonDocument(QJsonObject{
                                        {QStringLiteral("action"), QStringLiteral("show_diff")},
                                        {QStringLiteral("pane_id"), paneId},
                                        {QStringLiteral("path"), targetFile},
                                        {QStringLiteral("old"), QStringLiteral("old\n")},
                                        {QStringLiteral("new"), QStringLiteral("new\n")},
                                    })
                                        .toJson(QJsonDocument::Compact) +
                                    '\n';
            QVERIFY(cortlandd::writeAllFd(diffFd, line.constData(), line.size(), 2000));
            ::shutdown(diffFd, SHUT_WR);
        }

        auto runCtl = [&](const QStringList& args, QByteArray& stdoutOut) -> int {
            QProcess p;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("CORTLAND_SOCKET_PATH"), ctrlSock);
            env.remove(QStringLiteral("CORTLAND_PANE_ID"));
            p.setProcessEnvironment(env);
            p.start(ctlBin, args);
            if (!p.waitForFinished(5000)) return -1;
            stdoutOut = p.readAllStandardOutput();
            return p.exitCode();
        };

        // 1. cortland-ctl approval list answers with the parked approval!
        QByteArray approvalOut;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            if (runCtl({QStringLiteral("approval"), QStringLiteral("list")}, approvalOut) != 0) return false;
            return !QJsonDocument::fromJson(approvalOut).array().isEmpty();
        }()), 3000);
        const QJsonArray approvals = QJsonDocument::fromJson(approvalOut).array();
        QCOMPARE(approvals.size(), 1);
        const int approvalId = approvals.first().toObject().value(QStringLiteral("id")).toInt();
        QVERIFY(approvalId > 0);
        QCOMPARE(approvals.first().toObject().value(QStringLiteral("pane_id")).toString(), paneId);

        // 2. cortland-ctl agent-list answers with no window attached (state == ready while approval parked).
        QByteArray agentOut;
        QCOMPARE(runCtl({QStringLiteral("agent-list")}, agentOut), 0);
        const QJsonArray agents = QJsonDocument::fromJson(agentOut).array();
        QCOMPARE(agents.size(), 1);
        QCOMPARE(agents.first().toObject().value(QStringLiteral("pane_id")).toString(), paneId);
        QCOMPARE(agents.first().toObject().value(QStringLiteral("state")).toString(), QStringLiteral("ready"));

        // 3. cortland-ctl pane list answers with no window attached.
        QByteArray paneOut;
        QCOMPARE(runCtl({QStringLiteral("pane"), QStringLiteral("list")}, paneOut), 0);
        const QJsonObject paneResp = QJsonDocument::fromJson(paneOut).object();
        QVERIFY(paneResp.value(QStringLiteral("ok")).toBool());
        const QJsonArray panes = paneResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("panes")).toArray();
        QCOMPARE(panes.size(), 1);
        QCOMPARE(panes.first().toObject().value(QStringLiteral("pane_id")).toString(), paneId);
        QCOMPARE(panes.first().toObject().value(QStringLiteral("agent_status")).toString(), QStringLiteral("ready"));

        // 4. cortland-ctl approval accept <id> resolves the parked show_diff!
        QByteArray acceptOut;
        QCOMPARE(runCtl({QStringLiteral("approval"), QStringLiteral("accept"), QString::number(approvalId)}, acceptOut), 0);

        QByteArray diffReply;
        QElapsedTimer waitReply;
        waitReply.start();
        while (!diffReply.contains('\n') && waitReply.elapsed() < 3000) {
            pollfd p{diffFd, POLLIN, 0};
            if (::poll(&p, 1, 200) > 0) {
                char tmp[1024];
                const ssize_t n = ::recv(diffFd, tmp, sizeof tmp, 0);
                if (n > 0) diffReply.append(tmp, n);
                else break;
            }
        }
        const QJsonObject diffObj = QJsonDocument::fromJson(diffReply.trimmed()).object();
        QVERIFY(diffObj.value(QStringLiteral("ok")).toBool());
        QCOMPARE(diffObj.value(QStringLiteral("accepted")).toBool(), true);

        // 5. singleinstance::forwardNewTab treats no_window as NotRunning so relaunch opens GUI!
        QCOMPARE(singleinstance::forwardNewTab(ctrlSock, {}, {}, 2000), singleinstance::Result::NotRunning);

        DaemonPty::killSession(sid, sock);
    }

    // A hook with a controlling terminal (agy's hooks, Pi's extension) reports
    // status as OSC 666 in the pane's output, not over the socket. cortlandd
    // must pick it up itself: agent_list, agent_summary and pane_list read
    // only its state, with or without a window.
    void oscAgentStatusInOutputUpdatesDaemonState() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-osc-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        const QString paneId = QStringLiteral("33333333-4444-4555-8666-777777777777");
        const QString gate = dir.filePath(QStringLiteral("go"));
        // The first sequence is split across two writes, as a slow hook's
        // output can be; the second waits for the test to say go.
        const QString script = QStringLiteral(
                                   "printf '\\033]666;vte.ext.cortland.agent=bu'; sleep 0.2; "
                                   "printf 'sy\\033\\\\'; "
                                   "while [ ! -e '%1' ]; do sleep 0.05; done; "
                                   "printf '\\033]666;vte.ext.cortland.agent=done\\033\\\\'; exec sleep 30")
                                   .arg(gate);
        QString sid;
        {
            DaemonPty pty;
            pty.setSpawnMetadata({{QStringLiteral("paneId"), paneId},
                                  {QStringLiteral("tabId"), QStringLiteral("cccccccc-dddd-4eee-8fff-000000000000")},
                                  {QStringLiteral("title"), QStringLiteral("osc-repo")}});
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), script}, dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            sid = pty.sessionId();
        }
        auto cleanupSession = qScopeGuard([&] { DaemonPty::killSession(sid, sock); });

        auto stateOf = [&]() -> QString {
            const QJsonObject rep = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("agent_list")}});
            const QJsonArray agents =
                rep.value(QStringLiteral("result")).toObject().value(QStringLiteral("agents")).toArray();
            for (const QJsonValue& v : agents) {
                const QJsonObject a = v.toObject();
                if (a.value(QStringLiteral("pane_id")).toString() == paneId)
                    return a.value(QStringLiteral("state")).toString();
            }
            return QStringLiteral("idle");
        };

        QTRY_COMPARE_WITH_TIMEOUT(stateOf(), QStringLiteral("working"), 3000);
        {
            QFile go(gate);
            QVERIFY(go.open(QIODevice::WriteOnly));
        }
        QTRY_COMPARE_WITH_TIMEOUT(stateOf(), QStringLiteral("done"), 3000);
    }

    void controlSocketSubscribersDoNotBlockIdleExit() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-idle-ctrl-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon server(sock, 250, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QSignalSpy idle(server.server, &cortlandd::DaemonServer::idleTimeout);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        // Connect a long-lived `events` follower on the control socket (like Waybar / cortland-api).
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        QVERIFY(fd >= 0);
        auto closeFd = qScopeGuard([&] { ::close(fd); });
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const QByteArray enc = QFile::encodeName(ctrlSock);
        std::memcpy(addr.sun_path, enc.constData(), size_t(enc.size()));
        QCOMPARE(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
        const QByteArray sub = QByteArrayLiteral("{\"action\":\"events\",\"backlog\":true}\n");
        QVERIFY(cortlandd::writeAllFd(fd, sub.constData(), sub.size(), 1000));

        // Despite the open control-socket subscriber, idleTimeout MUST fire with
        // 0 sessions, 0 parked approvals, and no WindowAttach client.
        QVERIFY2(idle.wait(2000), "control-socket subscriber kept cortlandd alive past idle timeout");
    }

    void fallbackWhenStep1DaemonRejectsWindowAttach() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-fallback-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        // Simulate Step-1 v2 cortlandd: replies FrameType::Error("unknown frame type")
        // to WindowAttach and leaves the connection open.
        TestDaemon server(sock, 30000);
        server.setRejectWindowAttachForTest(true);
        QVERIFY(server.listen());
        QVERIFY(!server.ownsControlSocket());

        DaemonControlClient client;
        QElapsedTimer elapsed;
        elapsed.start();
        const bool ok = client.attach(sock, ctrlSock, false, 1500);
        QVERIFY(!ok);
        QVERIFY(!client.isAttached());
        QVERIFY(!client.ownsControlSocket());
        QVERIFY2(elapsed.elapsed() < 1000, "fallback should return immediately on Error frame without hanging");
        QVERIFY2(client.lastError().contains(QStringLiteral("unknown frame type")), qPrintable(client.lastError()));
    }

    void windowRecoversWhenDaemonDies() {
        // Part 1: cortlandd dies while window is attached -> restarts cortlandd,
        // reattaches WindowAttach, and ping on control socket answers.
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        {
            QTemporaryDir dir(QStringLiteral("/tmp/cd-recov-restart-XXXXXX"));
            QVERIFY(dir.isValid());
            const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
            const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

            QProcess daemon;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.remove(QStringLiteral("CORTLAND_SOCKET_PATH"));
            daemon.setProcessEnvironment(env);
            daemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--control-socket"), ctrlSock,
                               QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
            QVERIFY(daemon.waitForStarted(3000));
            QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock) && QFileInfo::exists(ctrlSock), 3000);

            qputenv("CORTLAND_DAEMON_BIN", QFile::encodeName(bin));
            qputenv("CORTLAND_DAEMON_IDLE_MS", "300");
            auto restoreEnv = qScopeGuard([&] {
                qunsetenv("CORTLAND_DAEMON_BIN");
                qunsetenv("CORTLAND_DAEMON_IDLE_MS");
                DaemonPty::setAutoStartEnabled(false);
                DaemonPty::setControlSocketPathOverride({});
            });
            DaemonPty::setSocketPathOverride(sock);
            DaemonPty::setControlSocketPathOverride(ctrlSock);
            DaemonPty::setAutoStartEnabled(true);

            DaemonControlClient client;
            client.setReconnectTimeoutMs(250);
            QVERIFY2(client.attach(sock, ctrlSock, false, 2000), qPrintable(client.lastError()));

            QSignalSpy reattachedSpy(&client, &DaemonControlClient::reattached);
            std::unique_ptr<IpcServer> fallbackServer;
            connect(&client, &DaemonControlClient::disconnected, this, [&] {
                if (client.attemptRestartAndReattach(2000)) return;
                fallbackServer = std::make_unique<IpcServer>(ctrlSock);
                connect(fallbackServer.get(), &IpcServer::request, this, [](IpcConnection* c, const QByteArray&) {
                    c->reply({{QStringLiteral("ok"), true}, {QStringLiteral("fallback"), true}});
                });
                fallbackServer->listen();
            });

            // Kill cortlandd abruptly (simulating crash or pkill -x cortlandd).
            daemon.kill();
            QVERIFY(daemon.waitForFinished(3000));

            // Window recovers by restarting cortlandd and reattaching!
            QTRY_VERIFY_WITH_TIMEOUT(reattachedSpy.count() >= 1, 5000);
            QVERIFY(client.isAttached());
            QVERIFY(!fallbackServer);
            const QJsonObject pingResp = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("ping")}});
            QVERIFY(pingResp.value(QStringLiteral("ok")).toBool());

            // Detach and let the restarted daemon exit cleanly on idle (or stop it).
            client.detach();
            // Spawn a short-lived idle timeout isn't needed; clean up via KillAll + detach.
            DaemonPty::killAllSessions(sock);
        }

        // Part 2: cortlandd dies and cannot be restarted -> falls back to in-process IpcServer.
        {
            QTemporaryDir dir(QStringLiteral("/tmp/cd-recov-fallback-XXXXXX"));
            QVERIFY(dir.isValid());
            const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
            const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

            auto server = std::make_unique<TestDaemon>(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                       cortlandd::kMaxRetainedExitedSessions, ctrlSock);
            QVERIFY(server->listen());

            DaemonPty::setAutoStartEnabled(false);
            DaemonPty::setSocketPathOverride(sock);
            DaemonPty::setControlSocketPathOverride(ctrlSock);

            DaemonControlClient client;
            client.setReconnectTimeoutMs(200);
            QVERIFY2(client.attach(sock, ctrlSock, false, 2000), qPrintable(client.lastError()));

            std::unique_ptr<IpcServer> fallbackServer;
            connect(&client, &DaemonControlClient::disconnected, this, [&] {
                if (client.attemptRestartAndReattach(500)) return;
                fallbackServer = std::make_unique<IpcServer>(ctrlSock);
                connect(fallbackServer.get(), &IpcServer::request, this, [](IpcConnection* c, const QByteArray&) {
                    c->reply({{QStringLiteral("ok"), true}, {QStringLiteral("fallback"), true}});
                });
                fallbackServer->listen();
            });

            // Destroy cortlandd while window is attached.
            server.reset();

            // Window falls back to binding in-process IpcServer and ping answers!
            QTRY_VERIFY_WITH_TIMEOUT(fallbackServer != nullptr, 3000);
            QJsonObject pingResp;
            QThread* caller = QThread::create([&] {
                pingResp = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("ping")}});
            });
            caller->start();
            QTRY_VERIFY_WITH_TIMEOUT(caller->isFinished(), 3000);
            delete caller;
            QVERIFY(pingResp.value(QStringLiteral("ok")).toBool());
            QCOMPARE(pingResp.value(QStringLiteral("fallback")).toBool(), true);
        }
    }

    void daemonDoesNotStealLiveControlSocket() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-nosteal-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        // Live in-process window already listening on cortland.sock.
        IpcServer liveWindowServer(ctrlSock);
        connect(&liveWindowServer, &IpcServer::request, this, [](IpcConnection* c, const QByteArray&) {
            c->reply({{QStringLiteral("ok"), true}, {QStringLiteral("from"), QStringLiteral("live-window")}});
        });
        QVERIFY(liveWindowServer.listen());

        // A new cortlandd starts pointed at the same control socket path.
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        // cortlandd must NOT take over the live control socket.
        QVERIFY(!server.ownsControlSocket());

        // WindowAttach sees ownsControlSocket == false.
        DaemonControlClient client;
        QVERIFY(!client.attach(sock, ctrlSock, false, 1000));
        QVERIFY(!client.ownsControlSocket());

        // Live window listener on ctrlSock is untouched and still answers ping.
        QJsonObject pingResp;
        QThread* caller = QThread::create([&] {
            pingResp = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("ping")}});
        });
        caller->start();
        QTRY_VERIFY_WITH_TIMEOUT(caller->isFinished(), 3000);
        delete caller;
        QVERIFY(pingResp.value(QStringLiteral("ok")).toBool());
        QCOMPARE(pingResp.value(QStringLiteral("from")).toString(), QStringLiteral("live-window"));
    }

    void buildMismatchAttemptsTakeoverAtMostOncePerProcess() {
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-mismatch-once-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        const QString countFile = dir.filePath(QStringLiteral("takeover.count"));
        const QString wrapper = dir.filePath(QStringLiteral("cortlandd-wrapper.sh"));
        {
            QFile f(wrapper);
            QVERIFY(f.open(QIODevice::WriteOnly));
            const QByteArray script =
                QByteArrayLiteral("#!/bin/sh\n") +
                QByteArrayLiteral("echo 1 >> \"") + QFile::encodeName(countFile) + QByteArrayLiteral("\"\n") +
                QByteArrayLiteral("export CORTLAND_DAEMON_BUILD_ID=bin-mismatch\n") +
                QByteArrayLiteral("exec \"") + QFile::encodeName(bin) + QByteArrayLiteral("\" \"$@\"\n");
            f.write(script);
            f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        }

        QProcess oldDaemon;
        QProcessEnvironment oldEnv = QProcessEnvironment::systemEnvironment();
        oldEnv.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("old-daemon"));
        oldDaemon.setProcessEnvironment(oldEnv);
        oldDaemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
        QVERIFY(oldDaemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock), 3000);

        qputenv("CORTLAND_DAEMON_BIN", QFile::encodeName(wrapper));
        qputenv("CORTLAND_DAEMON_BUILD_ID", "wanted-gui-id");
        DaemonPty::setSocketPathOverride(sock);
        DaemonPty::setAutoStartEnabled(true);
        const auto cleanupEnv = qScopeGuard([&] {
            qunsetenv("CORTLAND_DAEMON_BIN");
            qunsetenv("CORTLAND_DAEMON_BUILD_ID");
            DaemonPty::killAllSessions(sock);
            if (oldDaemon.state() != QProcess::NotRunning) {
                oldDaemon.kill();
                oldDaemon.waitForFinished(2000);
            }
        });

        // First startup check attempts takeover once, detects the mismatched
        // new daemon quickly (well under 2 s), and remembers the failure.
        QElapsedTimer elapsed;
        elapsed.start();
        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        const QVariantMap res = store.checkDaemonOnStartup(sock);
        QCOMPARE(res.value(QStringLiteral("upgraded")).toBool(), false);
        QVERIFY2(elapsed.elapsed() < 2000, qPrintable(QStringLiteral("takeover took %1 ms").arg(elapsed.elapsed())));

        // Subsequent pane spawns must NOT retry takeover even though the daemon
        // still reports "bin-mismatch" != "wanted-gui-id".
        elapsed.restart();
        for (int i = 0; i < 3; ++i) {
            DaemonPty pty;
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exit 0")},
                               dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            pty.closeSession();
        }
        QVERIFY2(elapsed.elapsed() < 2000, qPrintable(QStringLiteral("3 spawns took %1 ms").arg(elapsed.elapsed())));

        QFile cf(countFile);
        QVERIFY(cf.open(QIODevice::ReadOnly));
        const int invocations = cf.readAll().trimmed().split('\n').size();
        QCOMPARE(invocations, 1);
    }

    void sameBuildTakeoverIsNoOp() {
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-samebuild-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));

        QProcess daemon;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("same-build-id"));
        daemon.setProcessEnvironment(env);
        daemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
        QVERIFY(daemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock), 3000);
        const qint64 origPid = daemon.processId();
        const auto cleanupProc = qScopeGuard([&] {
            if (daemon.state() != QProcess::NotRunning) {
                daemon.kill();
                daemon.waitForFinished(2000);
            }
        });

        QProcess takeover;
        takeover.setProcessEnvironment(env);
        takeover.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--takeover"),
                             QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
        QVERIFY(takeover.waitForFinished(3000));
        QCOMPARE(takeover.exitCode(), 0);

        // Original daemon must still be alive and serving untouched.
        QCOMPARE(daemon.state(), QProcess::Running);
        QVERIFY(processAlive(pid_t(origPid)));
        const DaemonProbeResult probe = DaemonPty::probeDaemon(sock);
        QVERIFY(probe.running);
        QCOMPARE(probe.buildId, QStringLiteral("same-build-id"));
    }

    void secondWindowAttachRejectedWithAlreadyAttached() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-dupwin-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        DaemonControlClient first;
        QVERIFY2(first.attach(sock, ctrlSock, false, 1500), qPrintable(first.lastError()));
        QVERIFY(first.isAttached());
        QVERIFY(!first.alreadyAttached());

        // Second live WindowAttach must be rejected with already_attached.
        DaemonControlClient second;
        QVERIFY(!second.attach(sock, ctrlSock, false, 1500));
        QVERIFY(!second.isAttached());
        QVERIFY(second.alreadyAttached());

        // First window remains the active window and still receives forwarded requests.
        int forwardedCount = 0;
        connect(&first, &DaemonControlClient::forwardRequest, this,
                [&](int reqId, bool, qint64, const QString&, const QJsonObject&) {
                    ++forwardedCount;
                    first.sendForwardResponse(reqId, {{QStringLiteral("ok"), true}});
                });
        singleinstance::Result fwdRes = singleinstance::Result::NotRunning;
        QThread* caller = QThread::create([&] {
            fwdRes = singleinstance::forwardNewTab(ctrlSock, dir.path(), {}, 2000);
        });
        caller->start();
        QTRY_VERIFY_WITH_TIMEOUT(caller->isFinished(), 3000);
        delete caller;
        QCOMPARE(fwdRes, singleinstance::Result::Forwarded);
        QCOMPARE(forwardedCount, 1);

        // Once the first window detaches, a new window can attach cleanly.
        first.detach();
        QTRY_VERIFY_WITH_TIMEOUT(!server.hasAttachedWindow(), 2000);
        QVERIFY2(second.attach(sock, ctrlSock, false, 1500), qPrintable(second.lastError()));
        QVERIFY(second.isAttached());
        QVERIFY(!second.alreadyAttached());
    }

    void instanceLockContentionForwardsAndNeverOpensSecondWindow() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-lock-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        // Case 1: Holder acquires lock before its IPC server is ready; contender
        // retries and forwards once the server comes up, never acquiring the lock.
        singleinstance::InstanceLock holder;
        QVERIFY(holder.tryAcquire(ctrlSock));

        singleinstance::InstanceLock contenderLock;
        singleinstance::Result contenderRes = singleinstance::Result::NotRunning;
        QThread* contender = QThread::create([&] {
            contenderRes = singleinstance::acquireOrForward(ctrlSock, dir.path(), QStringLiteral("echo hi"),
                                                            contenderLock, 3000);
        });
        contender->start();

        // Delay starting the IPC server so the contender hits lock contention first.
        IpcServer server(ctrlSock);
        int newTabs = 0;
        connect(&server, &IpcServer::request, this, [&](IpcConnection* c, const QByteArray&) {
            ++newTabs;
            c->reply({{QStringLiteral("ok"), true}});
        });
        QTimer::singleShot(250, &server, [&] { QVERIFY(server.listen()); });

        QTRY_VERIFY_WITH_TIMEOUT(contender->isFinished(), 4000);
        delete contender;
        QCOMPARE(contenderRes, singleinstance::Result::Forwarded);
        QVERIFY(!contenderLock.isLocked());
        QCOMPARE(newTabs, 1);

        // Case 2: Holder holds lock on a dead/unresponsive socket; contender
        // times out and returns Refused (never opens a second window).
        const QString deadSock = dir.filePath(QStringLiteral("dead.sock"));
        singleinstance::InstanceLock deadHolder;
        QVERIFY(deadHolder.tryAcquire(deadSock));
        singleinstance::InstanceLock contenderLock2;
        const singleinstance::Result r2 =
            singleinstance::acquireOrForward(deadSock, {}, {}, contenderLock2, 350);
        QCOMPARE(r2, singleinstance::Result::Refused);
        QVERIFY(!contenderLock2.isLocked());
    }

    void windowReattachesAndForwardsRightAfterTakeover() {
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-takeover-win-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        QProcess oldDaemon;
        QProcessEnvironment oldEnv = QProcessEnvironment::systemEnvironment();
        oldEnv.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("win-takeover-old"));
        oldDaemon.setProcessEnvironment(oldEnv);
        oldDaemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--control-socket"), ctrlSock,
                              QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
        QVERIFY(oldDaemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock) && QFileInfo::exists(ctrlSock), 3000);

        QProcess newDaemon;
        const auto cleanupProcs = qScopeGuard([&] {
            if (oldDaemon.state() != QProcess::NotRunning) {
                oldDaemon.kill();
                oldDaemon.waitForFinished(2000);
            }
            if (newDaemon.state() != QProcess::NotRunning) {
                newDaemon.kill();
                newDaemon.waitForFinished(2000);
            }
        });

        DaemonControlClient winClient;
        int newTabCount = 0;
        connect(&winClient, &DaemonControlClient::forwardRequest, this,
                [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                    if (req.value(QStringLiteral("action")).toString() == QLatin1String("new_tab")) ++newTabCount;
                    winClient.sendForwardResponse(reqId, {{QStringLiteral("ok"), true}});
                });
        QVERIFY2(winClient.attach(sock, ctrlSock, false, 1500), qPrintable(winClient.lastError()));
        QSignalSpy reattachedSpy(&winClient, &DaemonControlClient::reattached);

        // Trigger live takeover to a new build id while window is attached.
        QProcessEnvironment newEnv = QProcessEnvironment::systemEnvironment();
        newEnv.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("win-takeover-new"));
        newDaemon.setProcessEnvironment(newEnv);
        newDaemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--control-socket"), ctrlSock,
                              QStringLiteral("--takeover"), QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
        QVERIFY(newDaemon.waitForStarted(3000));
        QVERIFY2(oldDaemon.waitForFinished(5000), "old daemon did not exit after handoff");

        // Window must transparently reattach to the new daemon.
        QTRY_VERIFY_WITH_TIMEOUT(reattachedSpy.count() >= 1, 3000);
        QVERIFY(winClient.isAttached());

        // Single-instance forwarding must work immediately after takeover.
        singleinstance::Result fwdRes = singleinstance::Result::NotRunning;
        QThread* caller = QThread::create([&] {
            fwdRes = singleinstance::forwardNewTab(ctrlSock, dir.path(), {}, 2000);
        });
        caller->start();
        QTRY_VERIFY_WITH_TIMEOUT(caller->isFinished(), 3000);
        delete caller;
        QCOMPARE(fwdRes, singleinstance::Result::Forwarded);
        QCOMPARE(newTabCount, 1);
    }

    void namedPaneTargetsWithAndWithoutWindow() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-namedtarget-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        DaemonPty::setSocketPathOverride(sock);
        DaemonPty pty;
        const QString paneUuid = QStringLiteral("11111111-1111-4111-8111-111111111482");
        pty.setSpawnMetadata(QJsonObject{
            {QStringLiteral("paneId"), paneUuid},
            {QStringLiteral("name"), QStringLiteral("worker-alpha")},
            {QStringLiteral("tabId"), QStringLiteral("tab-1")},
            {QStringLiteral("tabTitle"), QStringLiteral("SoloTab")},
            {QStringLiteral("cwd"), dir.path()},
        });
        QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                           dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(pty.lastError()));
        const auto cleanupPty = qScopeGuard([&] { pty.closeSession(); });

        auto callCtrl = [&](const QJsonObject& req) -> QJsonObject {
            QJsonObject resp;
            QThread* caller = QThread::create([&] { resp = sendIpcSync(ctrlSock, req); });
            caller->start();
            QElapsedTimer t;
            t.start();
            while (!caller->isFinished() && t.elapsed() < 3000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(10);
            }
            caller->wait(1000);
            delete caller;
            return resp;
        };

        // 1. With a window attached: Step 2b resolves named targets directly in
        //    cortlandd (pane name, short id, single-pane tab title) without
        //    requiring window forwarding.
        DaemonControlClient winClient;
        QVERIFY2(winClient.attach(sock, ctrlSock, false, 1500), qPrintable(winClient.lastError()));

        const QJsonObject stRespAttach = callCtrl({{QStringLiteral("action"), QStringLiteral("agent_status")},
                                                   {QStringLiteral("pane_id"), paneUuid},
                                                   {QStringLiteral("status"), QStringLiteral("working")},
                                                   {QStringLiteral("protocol_version"), 2}});
        QVERIFY(stRespAttach.value(QStringLiteral("ok")).toBool());

        const QJsonObject directWait = callCtrl({{QStringLiteral("action"), QStringLiteral("wait_agent_status")},
                                                 {QStringLiteral("pane_id"), QStringLiteral("worker-alpha")},
                                                 {QStringLiteral("status"), QStringLiteral("working")},
                                                 {QStringLiteral("timeout_ms"), 500}});
        QVERIFY2(directWait.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(directWait).toJson(QJsonDocument::Compact))));
        QCOMPARE(directWait.value(QStringLiteral("result")).toObject().value(QStringLiteral("matched")).toBool(), true);

        const QJsonObject directSend = callCtrl({{QStringLiteral("action"), QStringLiteral("pane_send_text")},
                                                 {QStringLiteral("pane_id"), QStringLiteral("worker-alpha")},
                                                 {QStringLiteral("text"), QStringLiteral("hi")}});
        QVERIFY(directSend.value(QStringLiteral("ok")).toBool());

        // 2. With no window attached: daemon resolves pane name, short id, and
        //    single-pane tab title itself, and replies like Automation on no match.
        winClient.detach();
        QTRY_VERIFY_WITH_TIMEOUT(!server.hasAttachedWindow(), 2000);

        const QJsonObject stResp = callCtrl({{QStringLiteral("action"), QStringLiteral("agent_status")},
                                             {QStringLiteral("pane_id"), paneUuid},
                                             {QStringLiteral("status"), QStringLiteral("working")},
                                             {QStringLiteral("protocol_version"), 2}});
        QVERIFY(stResp.value(QStringLiteral("ok")).toBool());

        for (const QString& target : {QStringLiteral("worker-alpha"), QStringLiteral("482"), QStringLiteral("SoloTab")}) {
            const QJsonObject r = callCtrl({{QStringLiteral("action"), QStringLiteral("wait_agent_status")},
                                            {QStringLiteral("pane_id"), target},
                                            {QStringLiteral("status"), QStringLiteral("working")},
                                            {QStringLiteral("timeout_ms"), 500}});
            QVERIFY2(r.value(QStringLiteral("ok")).toBool(),
                     qPrintable(QStringLiteral("target=%1 resp=%2")
                                    .arg(target, QString::fromUtf8(QJsonDocument(r).toJson(QJsonDocument::Compact)))));
            QCOMPARE(r.value(QStringLiteral("result")).toObject().value(QStringLiteral("matched")).toBool(), true);
        }

        const QJsonObject infoResp = callCtrl({{QStringLiteral("action"), QStringLiteral("pane_sandbox_info")},
                                               {QStringLiteral("pane_id"), QStringLiteral("worker-alpha")}});
        QVERIFY(infoResp.value(QStringLiteral("ok")).toBool());
        QCOMPARE(infoResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane_id")).toString(),
                 paneUuid);

        const QJsonObject missResp = callCtrl({{QStringLiteral("action"), QStringLiteral("wait_agent_status")},
                                               {QStringLiteral("pane_id"), QStringLiteral("no-such-pane")},
                                               {QStringLiteral("status"), QStringLiteral("working")},
                                               {QStringLiteral("timeout_ms"), 500}});
        QVERIFY(!missResp.value(QStringLiteral("ok")).toBool());
        const QString missErr = missResp.value(QStringLiteral("error")).toString();
        QVERIFY2(missErr.contains(QStringLiteral("no-such-pane")), qPrintable(missErr));
        QVERIFY2(!missErr.contains(QStringLiteral("Invalid arguments")), qPrintable(missErr));
    }

    void windowAttachTimeoutRetriesInBackgroundWithoutStealingControlSocket() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-attach-timeout-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        // Briefly stall the daemon's event loop so the initial WindowAttach times out
        // while the daemon is still alive and owns cortland.sock.
        QMetaObject::invokeMethod(server.server, [] { QThread::msleep(350); }, Qt::QueuedConnection);

        DaemonControlClient client;
        QSignalSpy reattachedSpy(&client, &DaemonControlClient::reattached);
        const bool ok = client.attach(sock, ctrlSock, false, 120);
        QVERIFY(!ok);
        QVERIFY(!client.isAttached());
        QVERIFY(!client.alreadyAttached());
        QVERIFY2(client.timedOut(), qPrintable(client.lastError()));
        QVERIFY(DaemonControlClient::isControlSocketAlive(ctrlSock));

        // Do NOT fall back to startLocalIpc(); retry in the background instead.
        QElapsedTimer nonBlocking;
        nonBlocking.start();
        client.startBackgroundAttach(sock, ctrlSock, false);
        QVERIFY(nonBlocking.elapsed() < 50);

        QTRY_VERIFY_WITH_TIMEOUT(reattachedSpy.count() >= 1, 3000);
        QVERIFY(client.isAttached());
        QVERIFY(client.ownsControlSocket());
        QVERIFY(server.hasAttachedWindow());

        // Daemon still owns cortland.sock and answers ping cleanly.
        QJsonObject pingResp;
        QThread* caller = QThread::create([&] {
            pingResp = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("ping")}});
        });
        caller->start();
        QTRY_VERIFY_WITH_TIMEOUT(caller->isFinished(), 3000);
        delete caller;
        QVERIFY(pingResp.value(QStringLiteral("ok")).toBool());
    }

    // --- Step 2b tests: tasks, agent mail, worktrees, headless spawn, pane_read/wait_output, takeover ---

    void paneLaunchParityBetweenWindowAndHeadless() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-launch-parity-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[shell]\nprogram = \"/bin/bash\"\n");
        }
        Config cfg(cfgPath);

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock, cfgPath);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        // Attach once so cortlandd records the window's environment, then detach.
        {
            DaemonControlClient winClient;
            QVERIFY2(winClient.attach(sock, ctrlSock, false, 2000), qPrintable(winClient.lastError()));
            winClient.detach();
            QTRY_VERIFY_WITH_TIMEOUT(!server.hasAttachedWindow(), 2000);
        }

        // Start a source session so headless pane_split can split from it.
        DaemonPty::setSocketPathOverride(sock);
        const QString srcUuid = QStringLiteral("22222222-2222-4222-8222-222222222000");
        {
            DaemonPty srcPty;
            srcPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), srcUuid}, {QStringLiteral("cwd"), dir.path()}});
            QVERIFY2(srcPty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 20")},
                                  dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(srcPty.lastError()));
        }

        const QString headlessOut = dir.filePath(QStringLiteral("headless.out"));
        const QString windowOut = dir.filePath(QStringLiteral("window.out"));
        const QString script =
            QStringLiteral("env | sort > \"$OUT_FILE\"; printf 'ARG:%s\\n' \"$@\" >> \"$OUT_FILE\"; exec sleep 10");

        auto callCtrl = [&](const QJsonObject& req) -> QJsonObject {
            QJsonObject resp;
            QThread* caller = QThread::create([&] { resp = sendIpcSync(ctrlSock, req); });
            caller->start();
            QElapsedTimer t;
            t.start();
            while (!caller->isFinished() && t.elapsed() < 5000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(10);
            }
            caller->wait(1000);
            delete caller;
            return resp;
        };

        // 1. Spawn worker headlessly through cortlandd (no window attached).
        const QJsonObject splitResp = callCtrl({
            {QStringLiteral("action"), QStringLiteral("pane_split")},
            {QStringLiteral("pane_id"), srcUuid},
            {QStringLiteral("direction"), QStringLiteral("right")},
            {QStringLiteral("cwd"), dir.path()},
            {QStringLiteral("env"), QJsonArray{QStringLiteral("PARITY_EXTRA=42"), QStringLiteral("OUT_FILE=") + headlessOut}},
            {QStringLiteral("command"), QJsonArray{QStringLiteral("sh"), QStringLiteral("-c"), script,
                                                   QStringLiteral("--"), QStringLiteral("a"), QStringLiteral("b")}},
        });
        QVERIFY2(splitResp.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(splitResp).toJson(QJsonDocument::Compact))));

        // 2. Spawn the same worker request through the window path's shared builder + DaemonPty.
        const QString winPaneUuid = QStringLiteral("22222222-2222-4222-8222-222222222101");
        panelaunch::Request winReq;
        winReq.paneId = winPaneUuid;
        winReq.startDirectory = dir.path();
        winReq.argv = {QStringLiteral("sh"), QStringLiteral("-c"), script, QStringLiteral("--"),
                       QStringLiteral("a"), QStringLiteral("b")};
        winReq.extraEnv = {QStringLiteral("PARITY_EXTRA=42"), QStringLiteral("OUT_FILE=") + windowOut};
        winReq.controlSocketPath = ctrlSock;
        winReq.sandboxSocketPath = cortlandd::sandboxControlSocketPath(ctrlSock);
        winReq.daemonSocketPath = sock;
        const panelaunch::Spec winSpec = panelaunch::buildSpec(panelaunch::configFields(&cfg), winReq);
        const panelaunch::Result winLaunch = panelaunch::prepare(winSpec);
        QVERIFY(winLaunch.ok);

        DaemonPty winPty;
        winPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), winPaneUuid}, {QStringLiteral("cwd"), dir.path()}});
        QVERIFY2(winPty.start(winLaunch.program, winLaunch.args, winLaunch.workingDirectory, winLaunch.env, 80, 24, 0, 0),
                 qPrintable(winPty.lastError()));

        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(headlessOut) && QFileInfo::exists(windowOut), 5000);
        QTest::qWait(100);

        auto normalize = [](const QString& path) -> QStringList {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) return {};
            QStringList out;
            for (const QString& line : QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
                if (line.startsWith(QStringLiteral("CORTLAND_PANE_ID="))) continue;
                if (line.startsWith(QStringLiteral("OUT_FILE="))) continue;
                if (line.startsWith(QStringLiteral("STARSHIP_SESSION_KEY="))) continue;
                if (line.startsWith(QStringLiteral("_="))) continue;
                out << line;
            }
            return out;
        };

        const QStringList headlessLines = normalize(headlessOut);
        const QStringList windowLines = normalize(windowOut);
        QVERIFY(!headlessLines.isEmpty());
        QVERIFY(headlessLines.contains(QStringLiteral("ARG:a")));
        QVERIFY(headlessLines.contains(QStringLiteral("ARG:b")));
        QVERIFY(headlessLines.contains(QStringLiteral("PARITY_EXTRA=42")));
        QVERIFY(headlessLines.contains(QStringLiteral("CORTLAND_ENV=1")));
        QVERIFY(headlessLines.contains(QStringLiteral("TERM_PROGRAM=Cortland")));
        QVERIFY(headlessLines.contains(QStringLiteral("COLORTERM=truecolor")));
        QCOMPARE(headlessLines, windowLines);

        winPty.closeSession();
        DaemonPty::killAllSessions(sock);
    }

    void reloadOpenTasksFromTaskFileOnFreshDaemon() {
        const QString ctlBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-reload-tasks-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        // 1. Write an open task file on disk (the way a 2a/2b window writes it),
        //    with leadPane and worker paneId recorded in the hidden JSON block.
        const QString leadUuid = QStringLiteral("77777777-7777-4777-8777-777777777001");
        const QString workerUuid = QStringLiteral("77777777-7777-4777-8777-777777777002");
        const QString tasksFolder = taskboard::tasksDir({}, dir.path());
        taskboard::Task persisted;
        persisted.id = QStringLiteral("tu7cw");
        persisted.title = QStringLiteral("survive-2a-to-2b");
        persisted.request = QStringLiteral("keep open tasks alive across upgrade");
        persisted.leadPane = leadUuid;
        persisted.file = QDir(tasksFolder).filePath(QStringLiteral("tu7cw.md"));
        persisted.created = QDateTime::currentDateTimeUtc();
        persisted.workers << taskboard::Worker{QStringLiteral("tu7cw.1"), workerUuid, QStringLiteral("impl"),
                                               QStringLiteral("implement it"), QStringLiteral("tests pass"),
                                               QStringLiteral("worker"), QStringLiteral("working")};
        persisted.nextWorker = 2;
        QString writeErr;
        QVERIFY2(taskboard::createNew(persisted.file, taskboard::render(persisted), &writeErr), qPrintable(writeErr));

        // 2. Start a brand-new daemon with NO in-memory task state (simulating 2a->2b takeover).
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        // 3. Live lead and worker sessions exist in that directory.
        DaemonPty::setSocketPathOverride(sock);
        const QString workerScript = dir.filePath(QStringLiteral("reloaded-worker.sh"));
        {
            QFile f(workerScript);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QStringLiteral("#!/bin/sh\n"
                                   "set -e\n"
                                   "sleep 0.25\n"
                                   "\"%1\" report \"reloaded worker reporting in\"\n"
                                   "sleep 10\n")
                        .arg(ctlBin)
                        .toUtf8());
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }

        DaemonPty leadPty;
        leadPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadUuid}, {QStringLiteral("cwd"), dir.path()}});
        QVERIFY2(leadPty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 15")},
                               dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(leadPty.lastError()));

        DaemonPty workerPty;
        workerPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), workerUuid}, {QStringLiteral("cwd"), dir.path()}});
        QVERIFY2(workerPty.start(QStringLiteral("/bin/sh"), {workerScript}, dir.path(),
                                 {QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrlSock,
                                  QStringLiteral("CORTLAND_PANE_ID=") + workerUuid},
                                 80, 24, 0, 0),
                 qPrintable(workerPty.lastError()));

        auto callCtrl = [&](const QJsonObject& req) -> QJsonObject {
            QJsonObject resp;
            QThread* caller = QThread::create([&] { resp = sendIpcSync(ctrlSock, req); });
            caller->start();
            QElapsedTimer t;
            t.start();
            while (!caller->isFinished() && t.elapsed() < 5000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(10);
            }
            caller->wait(1000);
            delete caller;
            return resp;
        };

        // 4. task_status immediately shows the reloaded task and its worker!
        const QJsonObject st = callCtrl({{QStringLiteral("action"), QStringLiteral("task_status")},
                                         {QStringLiteral("task"), QStringLiteral("tu7cw")}});
        QVERIFY2(st.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(st).toJson(QJsonDocument::Compact))));
        QCOMPARE(st.value(QStringLiteral("result")).toObject().value(QStringLiteral("task")).toString(),
                 QStringLiteral("tu7cw"));
        QCOMPARE(st.value(QStringLiteral("result")).toObject().value(QStringLiteral("lead")).toString(), leadUuid);

        // 5. wait_children on the lead wakes when the reloaded worker runs `cortland-ctl report`!
        const QJsonObject wc = callCtrl({{QStringLiteral("action"), QStringLiteral("wait_children")},
                                         {QStringLiteral("pane_id"), leadUuid},
                                         {QStringLiteral("timeout_ms"), 4000}});
        QVERIFY2(wc.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(wc).toJson(QJsonDocument::Compact))));
        QCOMPARE(wc.value(QStringLiteral("result")).toObject().value(QStringLiteral("matched")).toBool(), true);
        const QJsonArray evs = wc.value(QStringLiteral("result")).toObject().value(QStringLiteral("events")).toArray();
        QVERIFY(!evs.isEmpty());
        QCOMPARE(evs.first().toObject().value(QStringLiteral("type")).toString(), QStringLiteral("report"));
        QCOMPARE(evs.first().toObject().value(QStringLiteral("worker")).toString(), QStringLiteral("tu7cw.1"));

        workerPty.closeSession();
        leadPty.closeSession();
    }

    void paneReadAndWaitOutputNoWindow() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-read-headless-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        DaemonPty::setSocketPathOverride(sock);
        const QString paneUuid = QStringLiteral("33333333-3333-4333-8333-333333333001");
        {
            DaemonPty pty;
            pty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), paneUuid}, {QStringLiteral("cwd"), dir.path()}});
            // Emit OSC 133 C/D command record, first line, then delayed second line.
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"),
                               {QStringLiteral("-c"),
                                QStringLiteral("printf '\\033]133;C;ZWNobyBvawo=\\007cmd-out\\n\\033]133;D;0\\007'; "
                                               "echo FIRST_MARKER; sleep 0.35; echo SECOND_MARKER; exec sleep 10")},
                               dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            // Detach immediately so no window or PTY client is attached.
        }

        auto callCtrl = [&](const QJsonObject& req) -> QJsonObject {
            QJsonObject resp;
            QThread* caller = QThread::create([&] { resp = sendIpcSync(ctrlSock, req); });
            caller->start();
            QElapsedTimer t;
            t.start();
            while (!caller->isFinished() && t.elapsed() < 5000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(10);
            }
            caller->wait(1000);
            delete caller;
            return resp;
        };

        // 1. wait_output finds FIRST_MARKER (already buffered or arriving).
        const QJsonObject w1 = callCtrl({{QStringLiteral("action"), QStringLiteral("wait_output")},
                                         {QStringLiteral("pane_id"), paneUuid},
                                         {QStringLiteral("match"), QStringLiteral("FIRST_MARKER")},
                                         {QStringLiteral("timeout_ms"), 3000}});
        QVERIFY2(w1.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(w1).toJson(QJsonDocument::Compact))));
        QCOMPARE(w1.value(QStringLiteral("result")).toObject().value(QStringLiteral("matched")).toBool(), true);

        // 2. pane_read visible returns FIRST_MARKER with no window attached.
        const QJsonObject rVis = callCtrl({{QStringLiteral("action"), QStringLiteral("pane_read")},
                                           {QStringLiteral("pane_id"), paneUuid},
                                           {QStringLiteral("source"), QStringLiteral("visible")}});
        QVERIFY(rVis.value(QStringLiteral("ok")).toBool());
        QVERIFY(rVis.value(QStringLiteral("result")).toObject().value(QStringLiteral("text")).toString().contains(
            QStringLiteral("FIRST_MARKER")));

        // 3. pane_read recent gives a cursor, then wait_output waits live for SECOND_MARKER.
        const QJsonObject rRec1 = callCtrl({{QStringLiteral("action"), QStringLiteral("pane_read")},
                                            {QStringLiteral("pane_id"), paneUuid},
                                            {QStringLiteral("source"), QStringLiteral("recent")}});
        QVERIFY(rRec1.value(QStringLiteral("ok")).toBool());
        const QString cursor = rRec1.value(QStringLiteral("result")).toObject().value(QStringLiteral("cursor")).toString();
        QVERIFY(!cursor.isEmpty());

        const QJsonObject w2 = callCtrl({{QStringLiteral("action"), QStringLiteral("wait_output")},
                                         {QStringLiteral("pane_id"), paneUuid},
                                         {QStringLiteral("match"), QStringLiteral("SECOND_MARKER")},
                                         {QStringLiteral("timeout_ms"), 3000}});
        QVERIFY(w2.value(QStringLiteral("ok")).toBool());
        QCOMPARE(w2.value(QStringLiteral("result")).toObject().value(QStringLiteral("matched")).toBool(), true);

        // 4. pane_read recent with since cursor returns incremental tail without truncation.
        const QJsonObject rRec2 = callCtrl({{QStringLiteral("action"), QStringLiteral("pane_read")},
                                            {QStringLiteral("pane_id"), paneUuid},
                                            {QStringLiteral("source"), QStringLiteral("recent")},
                                            {QStringLiteral("since"), cursor}});
        QVERIFY(rRec2.value(QStringLiteral("ok")).toBool());
        QVERIFY(!rRec2.value(QStringLiteral("result")).toObject().value(QStringLiteral("truncated")).toBool());
        QVERIFY(rRec2.value(QStringLiteral("result")).toObject().value(QStringLiteral("text")).toString().contains(
            QStringLiteral("SECOND_MARKER")));

        // 5. pane_read format=json parses OSC 133 command records.
        const QJsonObject rJson = callCtrl({{QStringLiteral("action"), QStringLiteral("pane_read")},
                                            {QStringLiteral("pane_id"), paneUuid},
                                            {QStringLiteral("format"), QStringLiteral("json")}});
        QVERIFY(rJson.value(QStringLiteral("ok")).toBool());
        const QJsonArray cmds = rJson.value(QStringLiteral("result")).toObject().value(QStringLiteral("commands")).toArray();
        QCOMPARE(cmds.size(), 1);
        QCOMPARE(cmds.first().toObject().value(QStringLiteral("exit_code")).toInt(), 0);
        QVERIFY(cmds.first().toObject().value(QStringLiteral("output")).toString().contains(QStringLiteral("cmd-out")));

        DaemonPty::killAllSessions(sock);
    }

    void worktreeListAndRemoveNoWindow() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-wt-headless-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString repo = dir.filePath(QStringLiteral("repo"));
        QVERIFY(QDir().mkpath(repo));

        auto runGit = [&](const QStringList& args) {
            QProcess p;
            p.setWorkingDirectory(repo);
            p.start(QStringLiteral("git"), args);
            QVERIFY(p.waitForFinished(5000));
            QCOMPARE(p.exitCode(), 0);
        };
        runGit({QStringLiteral("init"), QStringLiteral("-b"), QStringLiteral("main")});
        runGit({QStringLiteral("config"), QStringLiteral("user.email"), QStringLiteral("test@example.com")});
        runGit({QStringLiteral("config"), QStringLiteral("user.name"), QStringLiteral("Test")});
        {
            QFile f(repo + QStringLiteral("/README.md"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("hello\n");
        }
        runGit({QStringLiteral("add"), QStringLiteral("README.md")});
        runGit({QStringLiteral("commit"), QStringLiteral("-m"), QStringLiteral("init")});

        // Create a linked worktree via worktree::ensure.
        const auto ensured = worktree::ensure(QStringLiteral("feat-headless"), repo);
        QVERIFY2(ensured.value.has_value(), qPrintable(ensured.error));

        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        auto callCtrl = [&](const QJsonObject& req) -> QJsonObject {
            QJsonObject resp;
            QThread* caller = QThread::create([&] { resp = sendIpcSync(ctrlSock, req); });
            caller->start();
            QElapsedTimer t;
            t.start();
            while (!caller->isFinished() && t.elapsed() < 5000) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(10);
            }
            caller->wait(1000);
            delete caller;
            return resp;
        };

        // 1. worktree_list works with no window attached.
        const QJsonObject listResp = callCtrl({{QStringLiteral("action"), QStringLiteral("worktree_list")},
                                               {QStringLiteral("cwd"), repo}});
        QVERIFY2(listResp.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(listResp).toJson(QJsonDocument::Compact))));
        const QJsonArray wts = listResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("worktrees")).toArray();
        QCOMPARE(wts.size(), 2);

        // 2. worktree_remove works with no window attached.
        const QJsonObject rmResp = callCtrl({{QStringLiteral("action"), QStringLiteral("worktree_remove")},
                                             {QStringLiteral("cwd"), repo},
                                             {QStringLiteral("worktree"), QStringLiteral("feat-headless")}});
        QVERIFY2(rmResp.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(rmResp).toJson(QJsonDocument::Compact))));

        const QJsonObject listAfter = callCtrl({{QStringLiteral("action"), QStringLiteral("worktree_list")},
                                                {QStringLiteral("cwd"), repo}});
        QVERIFY(listAfter.value(QStringLiteral("ok")).toBool());
        QCOMPARE(listAfter.value(QStringLiteral("result")).toObject().value(QStringLiteral("worktrees")).toArray().size(), 1);
    }

    void taskLifecycleAndWaitChildrenNoWindow() {
        const QString ctlBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-tasks-headless-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        // Start a lead session (no window attached!) that creates a task, spawns a
        // headless worker, waits on children, accepts the worker, and finishes the task.
        const QString resultFile = dir.filePath(QStringLiteral("lead-result.txt"));
        const QString workerScript = dir.filePath(QStringLiteral("worker.sh"));
        {
            QFile f(workerScript);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QStringLiteral("#!/bin/sh\n"
                                   "set -e\n"
                                   "\"%1\" ask \"need clarification\"\n"
                                   "\"%1\" report \"all done\"\n"
                                   "sleep 10\n")
                        .arg(ctlBin)
                        .toUtf8());
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }
        const QString leadScript = dir.filePath(QStringLiteral("lead.sh"));
        {
            QFile f(leadScript);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\n"
                    "set -e\n"
                    "TASK_JSON=$(\"$CTL\" task new \"build feature\" --title \"headless-test\")\n"
                    "TASK_ID=$(printf '%s' \"$TASK_JSON\" | sed -n 's/.*\"task\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p')\n"
                    "TASK_FILE=$(printf '%s' \"$TASK_JSON\" | sed -n 's/.*\"file\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p')\n"
                    "SPAWN_JSON=$(\"$CTL\" task spawn \"$TASK_ID\" --role impl --part \"do it\" --no-brief -- \"$WORKER_SCRIPT\")\n"
                    "WORKER_ID=$(printf '%s' \"$SPAWN_JSON\" | sed -n 's/.*\"worker\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p')\n"
                    "EVENTS=\"\"\n"
                    "for _ in 1 2 3; do\n"
                    "  EV=$(\"$CTL\" wait children --timeout 3000 || true)\n"
                    "  EVENTS=\"$EVENTS$EV\"\n"
                    "  case \"$EVENTS\" in *report*) break ;; esac\n"
                    "done\n"
                    "\"$CTL\" task accept \"$WORKER_ID\" \"looks good\" >/dev/null\n"
                    "\"$CTL\" task done \"$TASK_ID\" --force --summary \"finished\" >/dev/null\n"
                    "printf 'TASK=%s\\nFILE=%s\\nWORKER=%s\\nEVENTS=%s\\n' \"$TASK_ID\" \"$TASK_FILE\" \"$WORKER_ID\" \"$EVENTS\" > \"$RESULT_FILE\"\n"
                    "sleep 10\n");
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }

        DaemonPty::setSocketPathOverride(sock);
        const QString leadUuid = QStringLiteral("44444444-4444-4444-8444-444444444001");
        {
            DaemonPty leadPty;
            leadPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadUuid}, {QStringLiteral("cwd"), dir.path()}});
            const QStringList env = {
                QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrlSock,
                QStringLiteral("CORTLAND_PANE_ID=") + leadUuid,
                QStringLiteral("CTL=") + ctlBin,
                QStringLiteral("WORKER_SCRIPT=") + workerScript,
                QStringLiteral("RESULT_FILE=") + resultFile,
            };
            QVERIFY2(leadPty.start(QStringLiteral("/bin/sh"), {leadScript}, dir.path(), env, 80, 24, 0, 0),
                     qPrintable(leadPty.lastError()));
            // Detach immediately: zero windows, zero attached PTY clients!
        }

        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(resultFile), 8000);
        QFile rf(resultFile);
        QVERIFY(rf.open(QIODevice::ReadOnly));
        const QString resText = QString::fromUtf8(rf.readAll());
        QVERIFY2(resText.contains(QStringLiteral("TASK=t")), qPrintable(resText));
        QVERIFY2(resText.contains(QStringLiteral("WORKER=t")), qPrintable(resText));
        QVERIFY2(resText.contains(QStringLiteral("question")) || resText.contains(QStringLiteral("report")),
                 qPrintable(resText));

        // Task markdown file was written and contains the question, report, acceptance, and outcome.
        QString taskFilePath;
        for (const QString& line : resText.split(QLatin1Char('\n'))) {
            if (line.startsWith(QStringLiteral("FILE="))) taskFilePath = line.mid(5);
        }
        QVERIFY2(!taskFilePath.isEmpty() && QFileInfo::exists(taskFilePath), qPrintable(resText));
        QFile tf(taskFilePath);
        QVERIFY(tf.open(QIODevice::ReadOnly));
        const QString md = QString::fromUtf8(tf.readAll());
        QVERIFY(md.contains(QStringLiteral("build feature")));
        QVERIFY(md.contains(QStringLiteral("need clarification")));
        QVERIFY(md.contains(QStringLiteral("all done")));
        QVERIFY(md.contains(QStringLiteral("looks good")));
        QVERIFY(md.contains(QStringLiteral("finished")));

        DaemonPty::killAllSessions(sock);
    }

    // Connects to a control socket and sends one request line without
    // reading the reply; returns the fd (or -1).
    static int sendIpcNoReply(const QString& sockPath, const QJsonObject& req) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const QByteArray enc = QFile::encodeName(sockPath);
        std::memcpy(addr.sun_path, enc.constData(), size_t(enc.size()));
        const QByteArray line = QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n';
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
            !cortlandd::writeAllFd(fd, line.constData(), line.size(), 2000)) {
            ::close(fd);
            return -1;
        }
        return fd;
    }

    // An agent can't approve edits: not its own, not another agent's, and not
    // with --remember session. From a plain shell pane, or outside any pane,
    // the person still can.
    void approvalResolveRefusedFromAgentPanes() {
        const QString ctlBin =
            QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-selfapprove-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[approval]\nmode = \"ask\"\n");
        }
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock, cfgPath);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        // Each pane waits for an approval id in its own file, then runs
        // `cortland-ctl approval accept <id> $EXTRA` from inside the pane.
        const QString script = dir.filePath(QStringLiteral("resolver.sh"));
        {
            QFile f(script);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\n"
                    "while [ ! -s \"$ID_FILE\" ]; do sleep 0.05; done\n"
                    "\"$CTL\" approval accept \"$(cat \"$ID_FILE\")\" $EXTRA > \"$OUT_FILE.tmp\" 2>&1\n"
                    "echo \"exit=$?\" >> \"$OUT_FILE.tmp\"\n"
                    "mv \"$OUT_FILE.tmp\" \"$OUT_FILE\"\n"
                    "exec sleep 30\n");
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }
        QStringList sids;
        auto startPane = [&](const QString& paneId, const QString& name, const QString& extra) {
            DaemonPty pty;
            pty.setSpawnMetadata({{QStringLiteral("paneId"), paneId}});
            const QStringList env = {QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrlSock,
                                     QStringLiteral("CORTLAND_PANE_ID=") + paneId, QStringLiteral("CTL=") + ctlBin,
                                     QStringLiteral("ID_FILE=") + dir.filePath(name + QStringLiteral(".id")),
                                     QStringLiteral("OUT_FILE=") + dir.filePath(name + QStringLiteral(".out")),
                                     QStringLiteral("EXTRA=") + extra};
            const bool ok = pty.start(QStringLiteral("/bin/sh"), {script}, dir.path(), env, 80, 24, 0, 0);
            if (ok) sids << pty.sessionId();
            return ok;
        };
        const QString askerPane = QStringLiteral("55555555-0000-4000-8000-00000000000a");
        const QString agentPane = QStringLiteral("55555555-0000-4000-8000-00000000000b");
        const QString shellPane = QStringLiteral("55555555-0000-4000-8000-00000000000c");
        const QString session = QStringLiteral("--remember session");
        QVERIFY(startPane(askerPane, QStringLiteral("asker"), session));
        QVERIFY(startPane(agentPane, QStringLiteral("agent"), session));
        QVERIFY(startPane(shellPane, QStringLiteral("shell"), QString()));
        auto cleanupSessions = qScopeGuard([&] {
            for (const QString& sid : std::as_const(sids)) DaemonPty::killSession(sid, sock);
        });
        // The detector says the second pane runs an agent.
        QVERIFY(sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("agent_status")},
                                       {QStringLiteral("pane_id"), agentPane},
                                       {QStringLiteral("status"), QStringLiteral("busy")},
                                       {QStringLiteral("protocol_version"), 2}})
                    .value(QStringLiteral("ok"))
                    .toBool());

        // Park an approval for the asking pane; returns the fd waiting for its answer.
        auto park = [&](const QString& file) -> int {
            const int fd = sendIpcNoReply(ctrlSock, {{QStringLiteral("action"), QStringLiteral("show_diff")},
                                             {QStringLiteral("pane_id"), askerPane},
                                             {QStringLiteral("path"), dir.filePath(file)},
                                             {QStringLiteral("old"), QStringLiteral("old\n")},
                                             {QStringLiteral("new"), QStringLiteral("new\n")}});
            if (fd >= 0) ::shutdown(fd, SHUT_WR);
            return fd;
        };
        auto pendingIds = [&]() {
            QList<int> ids;
            const QJsonObject rep = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("approval_list")}});
            for (const QJsonValue& v :
                 rep.value(QStringLiteral("result")).toObject().value(QStringLiteral("approvals")).toArray())
                ids << v.toObject().value(QStringLiteral("id")).toInt();
            return ids;
        };
        auto writeFile = [&](const QString& name, const QByteArray& data) {
            QFile f(dir.filePath(name));
            return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
        };
        auto readOut = [&](const QString& name) {
            QFile f(dir.filePath(name + QStringLiteral(".out")));
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };

        const int fd1 = park(QStringLiteral("one.txt"));
        QVERIFY(fd1 >= 0);
        auto closeFd1 = qScopeGuard([&] { ::close(fd1); });
        QTRY_COMPARE_WITH_TIMEOUT(pendingIds().size(), 1, 3000);
        const int id1 = pendingIds().first();
        const QByteArray id1Text = QByteArray::number(id1);

        // 1. The asking pane can't approve its own edit.
        QVERIFY(writeFile(QStringLiteral("asker.id"), id1Text));
        QTRY_VERIFY_WITH_TIMEOUT(!readOut(QStringLiteral("asker")).isEmpty(), 5000);
        QVERIFY2(readOut(QStringLiteral("asker")).contains(QStringLiteral("person to decide")),
                 qPrintable(readOut(QStringLiteral("asker"))));
        QVERIFY(!readOut(QStringLiteral("asker")).contains(QStringLiteral("exit=0")));
        QCOMPARE(pendingIds(), QList<int>{id1});

        // 2. Another agent's pane can't approve it either.
        QVERIFY(writeFile(QStringLiteral("agent.id"), id1Text));
        QTRY_VERIFY_WITH_TIMEOUT(!readOut(QStringLiteral("agent")).isEmpty(), 5000);
        QVERIFY2(readOut(QStringLiteral("agent")).contains(QStringLiteral("person to decide")),
                 qPrintable(readOut(QStringLiteral("agent"))));
        QCOMPARE(pendingIds(), QList<int>{id1});

        // 3. A plain shell pane (no agent) may.
        QVERIFY(writeFile(QStringLiteral("shell.id"), id1Text));
        QTRY_VERIFY_WITH_TIMEOUT(!readOut(QStringLiteral("shell")).isEmpty(), 5000);
        QVERIFY2(readOut(QStringLiteral("shell")).contains(QStringLiteral("exit=0")),
                 qPrintable(readOut(QStringLiteral("shell"))));
        QTRY_VERIFY_WITH_TIMEOUT(pendingIds().isEmpty(), 3000);

        // 4. So may a caller outside any pane (the test process).
        const int fd2 = park(QStringLiteral("two.txt"));
        QVERIFY(fd2 >= 0);
        auto closeFd2 = qScopeGuard([&] { ::close(fd2); });
        QTRY_COMPARE_WITH_TIMEOUT(pendingIds().size(), 1, 3000);
        const QJsonObject outside = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("approval_resolve")},
                                                           {QStringLiteral("id"), pendingIds().first()},
                                                           {QStringLiteral("accepted"), false}});
        QVERIFY2(outside.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(outside).toJson(QJsonDocument::Compact))));
        QTRY_VERIFY_WITH_TIMEOUT(pendingIds().isEmpty(), 3000);
    }

    // Mail is typed into the pane, so it goes only to an agent: a pane running
    // another program (here cat, standing in for python or psql) keeps it
    // queued, the sender is told, and it goes once an agent runs there.
    void mailQueuedUntilAgentRunsInPane() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-mailagent-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        const QString paneId = QStringLiteral("66666666-0000-4000-8000-00000000000a");
        const QString typed = dir.filePath(QStringLiteral("typed.txt"));
        QString sid;
        {
            DaemonPty pty;
            pty.setSpawnMetadata({{QStringLiteral("paneId"), paneId}});
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec cat > '%1'").arg(typed)},
                               dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            sid = pty.sessionId();
        }
        auto cleanupSession = qScopeGuard([&] { DaemonPty::killSession(sid, sock); });
        auto typedText = [&] {
            QFile f(typed);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };

        const QJsonObject rep = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("pane_message")},
                                                       {QStringLiteral("pane_id"), paneId},
                                                       {QStringLiteral("text"), QStringLiteral("rm-rf-would-run-here")}});
        QVERIFY2(rep.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(rep).toJson(QJsonDocument::Compact))));
        QCOMPARE(rep.value(QStringLiteral("result")).toObject().value(QStringLiteral("queued")).toBool(), true);

        // Nothing is typed into the non-agent program.
        QTest::qWait(2000);
        QVERIFY2(!typedText().contains(QStringLiteral("rm-rf-would-run-here")), qPrintable(typedText()));

        // The detector sees an agent: the queued message goes.
        QVERIFY(sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("agent_status")},
                                       {QStringLiteral("pane_id"), paneId},
                                       {QStringLiteral("status"), QStringLiteral("busy")},
                                       {QStringLiteral("protocol_version"), 2}})
                    .value(QStringLiteral("ok"))
                    .toBool());
        QTRY_VERIFY_WITH_TIMEOUT(typedText().contains(QStringLiteral("rm-rf-would-run-here")), 5000);

        // Sent to an agent, it isn't queued.
        const QJsonObject direct = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("pane_message")},
                                                          {QStringLiteral("pane_id"), paneId},
                                                          {QStringLiteral("text"), QStringLiteral("second")}});
        QVERIFY(direct.value(QStringLiteral("ok")).toBool());
        QVERIFY(!direct.value(QStringLiteral("result")).toObject().contains(QStringLiteral("queued")));
        QTRY_VERIFY_WITH_TIMEOUT(typedText().contains(QStringLiteral("second")), 5000);
    }

    // Task log entries mark the file dirty; a burst is written once, a moment
    // later, and a finished task is on disk complete at once.
    void taskLogEntriesCoalesceFileWrites() {
        const QString ctlBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        QTemporaryDir dir(QStringLiteral("/tmp/cd-taskwrites-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        // A lead pane starts the task (task new runs only inside a pane).
        const QString out = dir.filePath(QStringLiteral("task.json"));
        const QString leadUuid = QStringLiteral("77777777-0000-4000-8000-00000000000a");
        QString sid;
        {
            DaemonPty pty;
            pty.setSpawnMetadata({{QStringLiteral("paneId"), leadUuid}, {QStringLiteral("cwd"), dir.path()}});
            const QStringList env = {QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrlSock,
                                     QStringLiteral("CORTLAND_PANE_ID=") + leadUuid, QStringLiteral("CTL=") + ctlBin,
                                     QStringLiteral("OUT=") + out};
            QVERIFY(pty.start(QStringLiteral("/bin/sh"),
                              {QStringLiteral("-c"), QStringLiteral("\"$CTL\" task new 'coalesce' > \"$OUT.tmp\" && "
                                                                    "mv \"$OUT.tmp\" \"$OUT\"; exec sleep 30")},
                              dir.path(), env, 80, 24, 0, 0));
            sid = pty.sessionId();
        }
        auto cleanupSession = qScopeGuard([&] { DaemonPty::killSession(sid, sock); });
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(out).size() > 0, 5000);
        QFile of(out);
        QVERIFY(of.open(QIODevice::ReadOnly));
        const QJsonObject created = QJsonDocument::fromJson(of.readAll()).object();
        const QJsonObject res = created.contains(QStringLiteral("result")) ? created.value(QStringLiteral("result")).toObject() : created;
        const QString taskId = res.value(QStringLiteral("task")).toString();
        const QString taskFile = res.value(QStringLiteral("file")).toString();
        QVERIFY2(!taskId.isEmpty() && QFileInfo::exists(taskFile), qPrintable(QString::fromUtf8(QJsonDocument(created).toJson())));
        auto readTask = [&] {
            QFile f(taskFile);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };
        auto writes = [&] {
            int n = 0;
            QMetaObject::invokeMethod(server.server, [&] { n = server.server->taskFileWritesForTest(); },
                                      Qt::BlockingQueuedConnection);
            return n;
        };
        auto note = [&](const QString& text) {
            return sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("task_note")},
                                          {QStringLiteral("task"), taskId},
                                          {QStringLiteral("text"), text}})
                .value(QStringLiteral("ok"))
                .toBool();
        };

        // 1. Thirty entries in quick succession: one write (two if the burst
        //    straddled the 250 ms window), not thirty.
        const int before = writes();
        QElapsedTimer burst;
        burst.start();
        for (int i = 0; i < 30; ++i) QVERIFY(note(QStringLiteral("burst-note-%1").arg(i)));
        const qint64 took = burst.elapsed();
        QTRY_VERIFY_WITH_TIMEOUT(readTask().contains(QStringLiteral("burst-note-29")), 3000);
        QTest::qWait(400);
        const int burstWrites = writes() - before;
        QVERIFY2(burstWrites >= 1 && burstWrites <= 1 + int(took / 250),
                 qPrintable(QStringLiteral("%1 writes for 30 entries in %2 ms").arg(burstWrites).arg(took)));
        for (int i = 0; i < 30; ++i) QVERIFY(readTask().contains(QStringLiteral("burst-note-%1").arg(i)));

        // 2. Entries just before done are on disk as soon as done answers.
        QVERIFY(note(QStringLiteral("last-note-a")));
        QVERIFY(note(QStringLiteral("last-note-b")));
        const QJsonObject done = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("task_done")},
                                                        {QStringLiteral("task"), taskId},
                                                        {QStringLiteral("force"), true},
                                                        {QStringLiteral("text"), QStringLiteral("all finished")}});
        QVERIFY2(done.value(QStringLiteral("ok")).toBool(), qPrintable(QString::fromUtf8(QJsonDocument(done).toJson())));
        const QString md = readTask();
        QVERIFY2(md.contains(QStringLiteral("last-note-a")) && md.contains(QStringLiteral("last-note-b")) &&
                     md.contains(QStringLiteral("all finished")),
                 qPrintable(md));
    }

    // A `wait children` whose client went away doesn't swallow the next
    // worker event: it is queued and the next wait returns it.
    void waitChildrenKeepsEventsWhenWaiterLeft() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-waitgone-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());
        DaemonPty::setSocketPathOverride(sock);

        const QString leadUuid = QStringLiteral("77777777-7777-4777-8777-777777777001");
        const QString workerUuid = QStringLiteral("77777777-7777-4777-8777-777777777002");
        const QString flag = dir.filePath(QStringLiteral("exit-now"));
        {
            DaemonPty leadPty;
            leadPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadUuid}});
            QVERIFY(leadPty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 20")},
                                  dir.path(), {}, 80, 24, 0, 0));
            DaemonPty workerPty;
            workerPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), workerUuid}});
            QVERIFY(workerPty.start(QStringLiteral("/bin/sh"),
                                    {QStringLiteral("-c"),
                                     QStringLiteral("while [ ! -e '%1' ]; do sleep 0.05; done; exit 3").arg(flag)},
                                    dir.path(), {}, 80, 24, 0, 0));
        }
        {
            DaemonControlClient win;
            win.setInitialTasksProvider([&] {
                return QJsonObject{{QStringLiteral("parentOf"), QJsonObject{{workerUuid, leadUuid}}}};
            });
            QVERIFY2(win.attach(sock, ctrlSock, false, 2000), qPrintable(win.lastError()));
            win.detach();
        }

        // A waiter that leaves before anything happens.
        const int gone = sendIpcNoReply(ctrlSock, {{QStringLiteral("action"), QStringLiteral("wait_children")},
                                                   {QStringLiteral("pane_id"), leadUuid},
                                                   {QStringLiteral("timeout_ms"), 20000}});
        QVERIFY(gone >= 0);
        QTest::qWait(300);
        ::close(gone);
        QTest::qWait(100);

        QFile f(flag);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        QTest::qWait(500);

        const QJsonObject rep = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("wait_children")},
                                                       {QStringLiteral("pane_id"), leadUuid},
                                                       {QStringLiteral("timeout_ms"), 2000}},
                                            4000);
        QVERIFY2(rep.value(QStringLiteral("ok")).toBool(), QJsonDocument(rep).toJson().constData());
        const QJsonObject result = rep.value(QStringLiteral("result")).toObject();
        QVERIFY2(result.value(QStringLiteral("matched")).toBool(), QJsonDocument(rep).toJson().constData());
        const QJsonArray events = result.value(QStringLiteral("events")).toArray();
        QCOMPARE(events.size(), 1);
        QCOMPARE(events.first().toObject().value(QStringLiteral("type")).toString(), QStringLiteral("exit"));
        QCOMPARE(events.first().toObject().value(QStringLiteral("exit_code")).toInt(), 3);

        DaemonPty::killAllSessions(sock);
    }

    // `task new` and a headless split ask git for the repository root; a slow
    // git must not stall the daemon's event loop meanwhile.
    void slowGitDoesNotBlockDaemonLoop() {
        const QString ctlBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        QTemporaryDir dir(QStringLiteral("/tmp/cd-slowgit-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        const QString fakes = dir.filePath(QStringLiteral("bin"));
        const QString marks = dir.filePath(QStringLiteral("marks"));
        QVERIFY(QDir().mkpath(fakes) && QDir().mkpath(marks));
        {
            QFile f(fakes + QStringLiteral("/git"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QStringLiteral("#!/bin/sh\ntouch '%1'/git.$$\nsleep 3\nexit 128\n").arg(marks).toUtf8());
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }
        // The daemon runs in this process: its git lookups see this PATH. Kept
        // until the end, since they happen in the background.
        const QByteArray oldPath = qgetenv("PATH");
        qputenv("PATH", (fakes + QStringLiteral(":/usr/bin:/bin")).toUtf8());
        const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
        auto gitCalls = [&] { return QDir(marks).entryList(QDir::Files).size(); };
        auto pingMs = [&] {
            QElapsedTimer t;
            t.start();
            const QJsonObject rep = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("ping")}}, 10000);
            return rep.value(QStringLiteral("ok")).toBool() ? t.elapsed() : qint64(-1);
        };

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());
        DaemonPty::setSocketPathOverride(sock);

        const QString leadUuid = QStringLiteral("88888888-8888-4888-8888-888888888001");
        const QString go = dir.filePath(QStringLiteral("go"));
        const QString result = dir.filePath(QStringLiteral("task.json"));
        {
            DaemonPty leadPty;
            leadPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadUuid}, {QStringLiteral("cwd"), dir.path()}});
            const QString script =
                QStringLiteral("while [ ! -e '%1' ]; do sleep 0.05; done; \"$CTL\" task new 'slow git' > '%2.tmp'; "
                               "mv '%2.tmp' '%2'; sleep 20")
                    .arg(go, result);
            QVERIFY(leadPty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), script}, dir.path(),
                                  {QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrlSock,
                                   QStringLiteral("CORTLAND_PANE_ID=") + leadUuid, QStringLiteral("CTL=") + ctlBin},
                                  80, 24, 0, 0));
        }

        // 1. A headless split (no window attached).
        QJsonObject splitResp;
        QThread* caller = QThread::create([&] {
            splitResp = sendIpcSync(ctrlSock,
                                    {{QStringLiteral("action"), QStringLiteral("pane_split")},
                                     {QStringLiteral("pane_id"), leadUuid},
                                     {QStringLiteral("direction"), QStringLiteral("right")},
                                     {QStringLiteral("command"), QJsonArray{QStringLiteral("sleep"), QStringLiteral("20")}}},
                                    10000);
        });
        caller->start();
        QTRY_VERIFY_WITH_TIMEOUT(gitCalls() >= 1, 5000);
        const qint64 duringSplit = pingMs();
        QTRY_VERIFY_WITH_TIMEOUT(caller->isFinished(), 10000);
        delete caller;
        QVERIFY2(splitResp.value(QStringLiteral("ok")).toBool(), QJsonDocument(splitResp).toJson().constData());
        QVERIFY2(duringSplit >= 0 && duringSplit < 1500, qPrintable(QString::number(duringSplit)));

        // 2. `task new` from a pane whose repository root isn't known yet.
        QTRY_VERIFY_WITH_TIMEOUT(gitCalls() >= 1, 1000);
        const int before = gitCalls();
        {
            QFile g(go);
            QVERIFY(g.open(QIODevice::WriteOnly));
        }
        QTRY_VERIFY_WITH_TIMEOUT(gitCalls() > before, 5000);
        const qint64 duringTaskNew = pingMs();
        QVERIFY2(duringTaskNew >= 0 && duringTaskNew < 1500, qPrintable(QString::number(duringTaskNew)));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(result), 10000);
        QFile rf(result);
        QVERIFY(rf.open(QIODevice::ReadOnly));
        const QByteArray out = rf.readAll();
        QVERIFY2(out.contains("\"task\"") && out.contains(".cortland/tasks/"), out.constData());

        DaemonPty::killAllSessions(sock);
    }

    // A window gets only the task that changed, not every task with its log;
    // a done task leaves memory once its workers' panes are gone (its file
    // stays), and those panes leave parentOf.
    void doneTasksEvictedAndPushesCarryOnlyChangedTask() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-taskstate-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        const QString leadUuid = QStringLiteral("99999999-9999-4999-8999-999999999001");
        const QString workerUuid = QStringLiteral("99999999-9999-4999-8999-999999999002");
        for (const QString& id : {leadUuid, workerUuid}) {
            DaemonPty pty;
            pty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), id}});
            QVERIFY(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 20")},
                              dir.path(), {}, 80, 24, 0, 0));
        }

        auto makeTask = [&](const QString& id, bool withWorker) {
            taskboard::Task t;
            t.id = id;
            t.title = id;
            t.request = QStringLiteral("request ") + id;
            t.leadPane = leadUuid;
            t.file = dir.filePath(id + QStringLiteral(".md"));
            t.created = QDateTime::currentDateTimeUtc();
            if (withWorker) {
                t.workers << taskboard::Worker{id + QStringLiteral(".1"), workerUuid, QStringLiteral("impl"),
                                               QStringLiteral("work"), {}, QStringLiteral("sleep 20"),
                                               QStringLiteral("working")};
                t.nextWorker = 2;
            }
            QString err;
            taskboard::save(t.file, taskboard::render(t), &err);
            return t;
        };
        const taskboard::Task a = makeTask(QStringLiteral("tevca"), true);
        const taskboard::Task b = makeTask(QStringLiteral("tevcb"), false);

        QJsonObject ack;
        const int win = rawWindowAttach(sock,
                                        {{QStringLiteral("initialTasks"),
                                          QJsonArray{taskboard::toJson(a), taskboard::toJson(b)}},
                                         {QStringLiteral("initialParentOf"), QJsonObject{{workerUuid, leadUuid}}}},
                                        ack);
        QVERIFY(win >= 0);
        const auto closeWin = qScopeGuard([&] { ::close(win); });
        // Attach still gets the full snapshot.
        QCOMPARE(ack.value(QStringLiteral("snapshot")).toObject().value(QStringLiteral("tasks")).toArray().size(), 2);

        auto ipc = [&](const QJsonObject& req) { return sendIpcSync(ctrlSock, req); };
        QVERIFY(ipc({{QStringLiteral("action"), QStringLiteral("task_note")},
                     {QStringLiteral("task"), a.id},
                     {QStringLiteral("text"), QStringLiteral("a note")}})
                    .value(QStringLiteral("ok"))
                    .toBool());
        const QJsonObject noteEv = readStateEventOfKind(win, QStringLiteral("tasks"));
        QVERIFY2(!noteEv.contains(QStringLiteral("tasks")), QJsonDocument(noteEv).toJson().constData());
        QCOMPARE(noteEv.value(QStringLiteral("task")).toObject().value(QStringLiteral("id")).toString(), a.id);
        QVERIFY(noteEv.value(QStringLiteral("parentOf")).toObject().contains(workerUuid));

        // Finishing A closes its worker's pane; then A leaves memory.
        QVERIFY(ipc({{QStringLiteral("action"), QStringLiteral("task_done")},
                     {QStringLiteral("task"), a.id},
                     {QStringLiteral("force"), true},
                     {QStringLiteral("text"), QStringLiteral("all finished")}})
                    .value(QStringLiteral("ok"))
                    .toBool());
        QList<QJsonObject> seen;
        QJsonObject removedEv;
        QElapsedTimer t;
        t.start();
        while (removedEv.isEmpty() && t.elapsed() < 3000) {
            const QJsonObject ev = readStateEventOfKind(win, QStringLiteral("tasks"), 3000, &seen);
            if (ev.isEmpty()) break;
            QVERIFY2(!ev.contains(QStringLiteral("tasks")), QJsonDocument(ev).toJson().constData());
            if (ev.value(QStringLiteral("removed")).toArray().contains(a.id)) removedEv = ev;
        }
        QVERIFY2(!removedEv.isEmpty(), "no tasks event removing the done task");
        QVERIFY(!removedEv.value(QStringLiteral("parentOf")).toObject().contains(workerUuid));

        QVERIFY(ipc({{QStringLiteral("action"), QStringLiteral("task_status")}, {QStringLiteral("task"), b.id}})
                    .value(QStringLiteral("ok"))
                    .toBool());
        QFile fa(a.file);
        QVERIFY(fa.open(QIODevice::ReadOnly));
        QVERIFY(fa.readAll().contains("all finished"));
        // The worker's pane is gone from parentOf: nothing reports to the lead.
        const QJsonObject wait = ipc({{QStringLiteral("action"), QStringLiteral("wait_children")},
                                     {QStringLiteral("pane_id"), leadUuid},
                                     {QStringLiteral("timeout_ms"), 200}});
        QVERIFY2(!wait.value(QStringLiteral("ok")).toBool(), QJsonDocument(wait).toJson().constData());

        DaemonPty::killAllSessions(sock);
    }

    // A done task evicted from memory still answers as done: status gives it
    // back from its file, and note/done/accept say it is already done.
    void evictedTaskAnswersAsDone() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-evicted-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        const QString leadUuid = QStringLiteral("99999999-9999-4999-8999-999999999101");
        const QString workerUuid = QStringLiteral("99999999-9999-4999-8999-999999999102");
        for (const QString& id : {leadUuid, workerUuid}) {
            DaemonPty pty;
            pty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), id}});
            QVERIFY(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 20")},
                              dir.path(), {}, 80, 24, 0, 0));
        }
        taskboard::Task t;
        t.id = QStringLiteral("tevcd");
        t.title = QStringLiteral("finished one");
        t.request = QStringLiteral("do the thing");
        t.leadPane = leadUuid;
        t.file = dir.filePath(t.id + QStringLiteral(".md"));
        t.created = QDateTime::currentDateTimeUtc();
        t.workers << taskboard::Worker{QStringLiteral("tevcd.1"), workerUuid, QStringLiteral("impl"),
                                       QStringLiteral("work"), {}, QStringLiteral("sleep 20"),
                                       QStringLiteral("working")};
        t.nextWorker = 2;
        QString err;
        QVERIFY2(taskboard::save(t.file, taskboard::render(t), &err), qPrintable(err));
        {
            DaemonControlClient win;
            win.setInitialTasksProvider([&] {
                return QJsonObject{{QStringLiteral("tasks"), QJsonArray{taskboard::toJson(t)}},
                                   {QStringLiteral("parentOf"), QJsonObject{{workerUuid, leadUuid}}}};
            });
            QVERIFY2(win.attach(sock, ctrlSock, false, 2000), qPrintable(win.lastError()));
            win.detach();
        }

        auto ipc = [&](const QJsonObject& req) { return sendIpcSync(ctrlSock, req); };
        auto json = [](const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact); };
        const QJsonObject done = ipc({{QStringLiteral("action"), QStringLiteral("task_done")},
                                      {QStringLiteral("task"), t.id},
                                      {QStringLiteral("force"), true},
                                      {QStringLiteral("text"), QStringLiteral("wrapped up")}});
        QVERIFY2(done.value(QStringLiteral("ok")).toBool(), json(done).constData());

        // Evicted once the worker's pane is gone (queued after task_done).
        const QString already = QStringLiteral("Task %1 is already done (%2)").arg(t.id, t.file);
        QTRY_COMPARE_WITH_TIMEOUT(ipc({{QStringLiteral("action"), QStringLiteral("task_done")},
                                       {QStringLiteral("task"), t.id},
                                       {QStringLiteral("force"), true}})
                                      .value(QStringLiteral("error"))
                                      .toString(),
                                  already, 3000);

        // Status: ok, done, its file, and the task as the file has it.
        const QJsonObject status =
            ipc({{QStringLiteral("action"), QStringLiteral("task_status")}, {QStringLiteral("task"), t.id}});
        QVERIFY2(status.value(QStringLiteral("ok")).toBool(), json(status).constData());
        const QJsonObject result = status.value(QStringLiteral("result")).toObject();
        QCOMPARE(result.value(QStringLiteral("task")).toString(), t.id);
        QVERIFY(result.value(QStringLiteral("done")).toBool());
        QCOMPARE(result.value(QStringLiteral("file")).toString(), t.file);
        QCOMPARE(result.value(QStringLiteral("title")).toString(), t.title);
        QCOMPARE(result.value(QStringLiteral("workers")).toArray().first().toObject().value(QStringLiteral("id")).toString(),
                 QStringLiteral("tevcd.1"));

        // Note, done again, and accept (by worker id and by pane id) say it's done.
        for (const QJsonObject& req :
             {QJsonObject{{QStringLiteral("action"), QStringLiteral("task_note")},
                          {QStringLiteral("task"), t.id},
                          {QStringLiteral("text"), QStringLiteral("late note")}},
              QJsonObject{{QStringLiteral("action"), QStringLiteral("task_done")},
                          {QStringLiteral("task"), t.id},
                          {QStringLiteral("force"), true}},
              QJsonObject{{QStringLiteral("action"), QStringLiteral("task_accept")},
                          {QStringLiteral("pane_id"), QStringLiteral("tevcd.1")}},
              QJsonObject{{QStringLiteral("action"), QStringLiteral("task_accept")},
                          {QStringLiteral("pane_id"), workerUuid}}}) {
            const QJsonObject rep = ipc(req);
            QVERIFY2(!rep.value(QStringLiteral("ok")).toBool(), json(rep).constData());
            QCOMPARE(rep.value(QStringLiteral("error")).toString(), already);
        }
        // An id that never existed is still missing.
        const QJsonObject missing =
            ipc({{QStringLiteral("action"), QStringLiteral("task_status")}, {QStringLiteral("task"), QStringLiteral("tzzzz")}});
        QCOMPARE(missing.value(QStringLiteral("error")).toString(), QStringLiteral("No task tzzzz"));
        QFile f(t.file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(!f.readAll().contains("late note"));

        DaemonPty::killAllSessions(sock);
    }

    void forwardedTaskSpawnWorksWithWindowAttached() {
        const QString ctlBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-tasks-win-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        // Attach a mock window that handles forwarded pane_split and tracks pushed tasks StateEvents.
        DaemonControlClient winClient;
        const QString workerPaneUuid = QStringLiteral("55555555-5555-4555-8555-555555555002");
        int splitForwardCount = 0;
        QList<QJsonObject> taskEvents;
        connect(&winClient, &DaemonControlClient::forwardRequest, this,
                [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                    if (req.value(QStringLiteral("action")).toString() == QLatin1String("pane_split")) {
                        ++splitForwardCount;
                        winClient.sendForwardResponse(
                            reqId, {{QStringLiteral("ok"), true},
                                    {QStringLiteral("result"),
                                     QJsonObject{{QStringLiteral("pane"),
                                                  QJsonObject{{QStringLiteral("pane_id"), workerPaneUuid},
                                                              {QStringLiteral("short_id"), QStringLiteral("002")}}}}}});
                    }
                });
        connect(&winClient, &DaemonControlClient::stateEvent, this, [&](const QJsonObject& ev) {
            if (ev.value(QStringLiteral("kind")).toString() == QLatin1String("tasks")) taskEvents << ev;
        });
        QVERIFY2(winClient.attach(sock, ctrlSock, false, 2000), qPrintable(winClient.lastError()));

        // Lead session stays attached to the window so task_spawn forwards visual pane_split.
        DaemonPty::setSocketPathOverride(sock);
        const QString leadUuid = QStringLiteral("55555555-5555-4555-8555-555555555001");
        const QString outFile = dir.filePath(QStringLiteral("spawn-out.txt"));
        const QString leadScript = dir.filePath(QStringLiteral("lead-win.sh"));
        {
            QFile f(leadScript);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\n"
                    "set -e\n"
                    "TASK_JSON=$(\"$CTL\" task new \"window task\")\n"
                    "TASK_ID=$(printf '%s' \"$TASK_JSON\" | sed -n 's/.*\"task\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p')\n"
                    "SPAWN_JSON=$(\"$CTL\" task spawn \"$TASK_ID\" --role reviewer --part \"review it\" --no-brief -- echo hi)\n"
                    "printf '%s\\n' \"$SPAWN_JSON\" > \"$OUT_FILE\"\n"
                    "sleep 10\n");
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }
        DaemonPty leadPty;
        leadPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadUuid}, {QStringLiteral("cwd"), dir.path()}});
        const QStringList env = {
            QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrlSock,
            QStringLiteral("CORTLAND_PANE_ID=") + leadUuid,
            QStringLiteral("CTL=") + ctlBin,
            QStringLiteral("OUT_FILE=") + outFile,
        };
        QVERIFY2(leadPty.start(QStringLiteral("/bin/sh"), {leadScript}, dir.path(), env, 80, 24, 0, 0),
                 qPrintable(leadPty.lastError()));

        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(outFile), 5000);
        QCOMPARE(splitForwardCount, 1);
        // The push that carries the worker's pane can land just after the
        // spawn reply the script waited for, so wait for it.
        auto lastWorkerPane = [&] {
            if (taskEvents.isEmpty()) return QString();
            return taskEvents.last().value(QStringLiteral("task")).toObject()
                .value(QStringLiteral("workers")).toArray().first().toObject()
                .value(QStringLiteral("paneId")).toString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(lastWorkerPane(), workerPaneUuid, 5000);
        // Pushes carry only the task that changed.
        QVERIFY(!taskEvents.last().contains(QStringLiteral("tasks")));

        winClient.detach();
        leadPty.closeSession();
    }

    // A headless worker at Claude's folder-trust prompt, before any hook: it
    // shows as ready, mail waits rather than answer the prompt (whose default
    // exits), Enter puts it back to idle with the mail still held, and a hook
    // delivers it. `report` says it was sent. `task done` ends the worker even
    // while the Agents inbox's view is attached to it.
    void headlessWorkerAtTheTrustPrompt() {
        const QString ctlBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        QTemporaryDir dir(QStringLiteral("/tmp/cd-trust-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient win;
        QList<QJsonObject> events;
        connect(&win, &DaemonControlClient::stateEvent, this, [&](const QJsonObject& ev) { events << ev; });
        QVERIFY2(win.attach(sock, ctrl, false, 2000), qPrintable(win.lastError()));
        auto cleanup = qScopeGuard([&] {
            win.detach();
            DaemonPty::killAllSessions(sock);
        });
        auto path = [&](const char* name) { return dir.filePath(QString::fromLatin1(name)); };
        auto read = [&](const char* name) {
            QFile f(path(name));
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };
        auto writeScript = [&](const char* name, const QByteArray& text) {
            QFile f(path(name));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(text);
        };
        const QByteArray d = dir.path().toUtf8(), ctl = ctlBin.toUtf8();
        // The prompt as Claude draws it: cursor moves between the words.
        writeScript("worker.sh",
                    "printf 'Quick safety check\\r\\nIs\\033[4Gthis\\033[9Ga\\033[11Gproject\\033[19Gyou\\033[23Gcreated"
                    "\\033[31Gor\\033[34Gone\\033[38Gyou\\033[42Gtrust?\\r\\n 1. Yes, I trust this folder\\r\\n 2. No, exit\\r\\n'\n"
                    "'" + ctl + "' report 'hello lead' > '" + d + "/report.out' 2> '" + d + "/report.err'\n"
                    "stty -echo\nexec cat >> '" + d + "/inbox.log'\n");
        writeScript("lead.sh",
                    "set -e\n"
                    "TID=$('" + ctl + "' task new trust | sed -n 's/.*\"task\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p')\n"
                    "'" + ctl + "' task spawn \"$TID\" --headless --role w --no-brief -- /bin/sh '" + d + "/worker.sh' > '" + d + "/spawn.tmp'\n"
                    "mv '" + d + "/spawn.tmp' '" + d + "/spawn.json'\n"
                    "while [ ! -e '" + d + "/go' ]; do sleep 0.05; done\n"
                    "'" + ctl + "' task done \"$TID\" --force > '" + d + "/done.json'\n"
                    "sleep 60\n");
        const QString leadPane = QStringLiteral("74747474-7474-4747-8747-747474747001");
        DaemonPty lead;
        lead.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadPane}, {QStringLiteral("cwd"), dir.path()}});
        QVERIFY2(lead.start(QStringLiteral("/bin/sh"), {path("lead.sh")}, dir.path(),
                            {QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrl, QStringLiteral("CORTLAND_PANE_ID=") + leadPane},
                            80, 24, 0, 0),
                 qPrintable(lead.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(path("spawn.json")), 10000);
        const QString pane = QJsonDocument::fromJson(read("spawn.json").toUtf8()).object().value(QStringLiteral("pane_id")).toString();
        QVERIFY(!pane.isEmpty());
        auto ipc = [&](const QJsonObject& req) { return sendIpcSync(ctrl, req, 5000); };
        auto stateOf = [&] {
            const QJsonArray panes = ipc({{QStringLiteral("action"), QStringLiteral("pane_list")}})
                                         .value(QStringLiteral("result")).toObject().value(QStringLiteral("panes")).toArray();
            for (const QJsonValue& v : panes)
                if (v.toObject().value(QStringLiteral("pane_id")).toString() == pane)
                    return v.toObject().value(QStringLiteral("agent_status")).toString();
            return QStringLiteral("gone");
        };

        // The report said it went (the lead runs no agent: queued, with a note).
        QTRY_COMPARE_WITH_TIMEOUT(read("report.out"), QStringLiteral("Sent to the lead.\n"), 5000);
        QVERIFY2(read("report.err").contains(QStringLiteral("queued")), qPrintable(read("report.err")));

        QTRY_COMPARE_WITH_TIMEOUT(stateOf(), QStringLiteral("ready"), 5000);
        const QJsonObject sent = ipc({{QStringLiteral("action"), QStringLiteral("pane_message")},
                                      {QStringLiteral("pane_id"), pane},
                                      {QStringLiteral("text"), QStringLiteral("mail-for-the-worker")}});
        QVERIFY2(sent.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(sent).toJson()));
        QVERIFY(sent.value(QStringLiteral("result")).toObject().value(QStringLiteral("queued")).toBool());
        QTest::qWait(1500);
        QVERIFY2(!read("inbox.log").contains(QStringLiteral("mail-for-the-worker")), qPrintable(read("inbox.log")));

        // Answered: idle until the hooks report, the mail still held.
        QVERIFY(ipc({{QStringLiteral("action"), QStringLiteral("pane_send_key")}, {QStringLiteral("pane_id"), pane},
                     {QStringLiteral("key"), QStringLiteral("enter")}})
                    .value(QStringLiteral("ok")).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(stateOf(), QStringLiteral("idle"), 3000);
        QTest::qWait(1000);
        QVERIFY(!read("inbox.log").contains(QStringLiteral("mail-for-the-worker")));
        ipc({{QStringLiteral("action"), QStringLiteral("agent_status")}, {QStringLiteral("pane_id"), pane},
             {QStringLiteral("status"), QStringLiteral("busy")}, {QStringLiteral("protocol_version"), 2}});
        QTRY_VERIFY_WITH_TIMEOUT(read("inbox.log").contains(QStringLiteral("mail-for-the-worker")), 5000);

        // The Agents inbox's view attaches (it keeps the worker headless).
        QString sid;
        for (const QJsonObject& ev : std::as_const(events))
            if (ev.value(QStringLiteral("kind")).toString() == QLatin1String("session_opened") &&
                ev.value(QStringLiteral("paneId")).toString() == pane)
                sid = ev.value(QStringLiteral("sessionId")).toString();
        QVERIFY(!sid.isEmpty());
        DaemonPty view;
        view.setWindowToken(win.windowToken());
        view.setKeepHeadless(true);
        QVERIFY2(view.attach(sid, 80, 24, 0, 0), qPrintable(view.lastError()));
        QTest::qWait(300);

        writeScript("go", "");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(path("done.json")) && !read("done.json").isEmpty(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(stateOf(), QStringLiteral("gone"), 5000);
    }

    // task spawn --headless with a window attached: no pane is asked of the
    // window; ten workers run in cortlandd, each announced to the window and
    // listed in its snapshot with its state, and each still reports, reads
    // and takes a reply by worker id.
    void headlessTaskSpawnWithWindowAttached() {
        const QString ctlBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctlBin).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-headless-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        QVERIFY(server.ownsControlSocket());

        DaemonControlClient winClient;
        int splitForwardCount = 0;
        QList<QJsonObject> opened;
        connect(&winClient, &DaemonControlClient::forwardRequest, this,
                [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                    if (req.value(QStringLiteral("action")).toString() == QLatin1String("pane_split")) ++splitForwardCount;
                    winClient.sendForwardResponse(reqId, {{QStringLiteral("ok"), false},
                                                          {QStringLiteral("error"), QStringLiteral("not here")}});
                });
        connect(&winClient, &DaemonControlClient::stateEvent, this, [&](const QJsonObject& ev) {
            if (ev.value(QStringLiteral("kind")).toString() == QLatin1String("session_opened")) opened << ev;
        });
        QVERIFY2(winClient.attach(sock, ctrlSock, false, 2000), qPrintable(winClient.lastError()));
        auto cleanup = qScopeGuard([&] {
            winClient.detach();
            DaemonPty::killAllSessions(sock);
        });

        DaemonPty::setSocketPathOverride(sock);
        constexpr int kWorkers = 10;
        const QString leadUuid = QStringLiteral("57575757-5757-4575-8575-575757575001");
        const QString outFile = dir.filePath(QStringLiteral("spawned.txt"));
        const QString leadScript = dir.filePath(QStringLiteral("lead.sh"));
        {
            QFile f(leadScript);
            QVERIFY(f.open(QIODevice::WriteOnly));
            // Each worker reports, then waits for a line and echoes it.
            f.write("#!/bin/sh\n"
                    "set -e\n"
                    "TASK_JSON=$(\"$CTL\" task new \"fan out\")\n"
                    "TASK_ID=$(printf '%s' \"$TASK_JSON\" | sed -n 's/.*\"task\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p')\n"
                    "i=0\n"
                    "while [ $i -lt 10 ]; do\n"
                    "  \"$CTL\" task spawn \"$TASK_ID\" --headless --role w$i --part \"part $i\" --no-brief -- "
                    "/bin/sh -c '\"$0\" report \"ready $1\"; read line; echo \"got:$line\"; sleep 30' \"$CTL\" $i >> \"$OUT_FILE.tmp\"\n"
                    "  i=$((i+1))\n"
                    "done\n"
                    "mv \"$OUT_FILE.tmp\" \"$OUT_FILE\"\n"
                    "sleep 30\n");
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }
        DaemonPty leadPty;
        leadPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadUuid}, {QStringLiteral("cwd"), dir.path()}});
        const QStringList env = {
            QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrlSock,
            QStringLiteral("CORTLAND_PANE_ID=") + leadUuid,
            QStringLiteral("CTL=") + ctlBin,
            QStringLiteral("OUT_FILE=") + outFile,
        };
        QVERIFY2(leadPty.start(QStringLiteral("/bin/sh"), {leadScript}, dir.path(), env, 80, 24, 0, 0),
                 qPrintable(leadPty.lastError()));

        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(outFile), 15000);
        QCOMPARE(splitForwardCount, 0);  // no pane was asked of the window
        QFile out(outFile);
        QVERIFY(out.open(QIODevice::ReadOnly));
        QStringList workers, panes;
        for (const QByteArray& line : out.readAll().split('\n')) {
            if (line.trimmed().isEmpty()) continue;
            const QJsonObject o = QJsonDocument::fromJson(line).object();
            QVERIFY2(o.value(QStringLiteral("headless")).toBool(), line.constData());
            workers << o.value(QStringLiteral("worker")).toString();
            panes << o.value(QStringLiteral("pane_id")).toString();
        }
        QCOMPARE(workers.size(), kWorkers);
        const QString taskId = workers.first().section(QLatin1Char('.'), 0, 0);

        // The window heard of each, marked headless (its Agents inbox).
        QTRY_COMPARE_WITH_TIMEOUT(opened.size(), kWorkers, 3000);
        for (const QJsonObject& ev : opened) {
            QVERIFY(ev.value(QStringLiteral("meta")).toObject().value(QStringLiteral("headless")).toBool());
            QVERIFY(panes.contains(ev.value(QStringLiteral("paneId")).toString()));
        }

        auto ipc = [&](const QJsonObject& req) { return sendIpcSync(ctrlSock, req, 5000); };
        // Every worker reported to its lead, from no pane.
        auto statuses = [&] {
            QStringList st;
            const QJsonObject rep = ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                         {QStringLiteral("task"), taskId}});
            for (const QJsonValue& w : rep.value(QStringLiteral("result")).toObject().value(QStringLiteral("workers")).toArray())
                st << w.toObject().value(QStringLiteral("status")).toString();
            return st;
        };
        QTRY_COMPARE_WITH_TIMEOUT(statuses(), QStringList(kWorkers, QStringLiteral("reported")), 15000);

        // Reply to one without opening it, by worker id: text, then Enter.
        const QString target = workers[3];
        const QJsonObject sent = ipc({{QStringLiteral("action"), QStringLiteral("pane_run")},
                                      {QStringLiteral("pane_id"), target},
                                      {QStringLiteral("text"), QStringLiteral("carry on")}});
        QVERIFY2(sent.value(QStringLiteral("ok")).toBool(), QJsonDocument(sent).toJson().constData());
        auto screen = [&](const QString& who) {
            return ipc({{QStringLiteral("action"), QStringLiteral("pane_read")}, {QStringLiteral("pane_id"), who}})
                .value(QStringLiteral("result")).toObject().value(QStringLiteral("text")).toString();
        };
        QTRY_VERIFY_WITH_TIMEOUT(screen(target).contains(QStringLiteral("got:carry on")), 5000);
        QVERIFY(!screen(workers[4]).contains(QStringLiteral("got:")));

        // pane_list shows all ten; a fresh window's snapshot lists them as
        // headless with their agent state, and they don't reopen as tabs.
        int listed = 0;
        for (const QJsonValue& v : ipc({{QStringLiteral("action"), QStringLiteral("pane_list")}})
                                       .value(QStringLiteral("result")).toObject().value(QStringLiteral("panes")).toArray())
            if (panes.contains(v.toObject().value(QStringLiteral("pane_id")).toString())) ++listed;
        QCOMPARE(listed, kWorkers);
        winClient.detach();
        DaemonControlClient again;
        QVERIFY2(again.attach(sock, ctrlSock, false, 2000), qPrintable(again.lastError()));
        int headless = 0;
        const QJsonObject snapSessions = again.snapshot().value(QStringLiteral("sessions")).toObject();
        for (const QJsonValue& v : snapSessions) {
            const QJsonObject e = v.toObject();
            if (!e.value(QStringLiteral("headless")).toBool()) continue;
            ++headless;
            QVERIFY(panes.contains(e.value(QStringLiteral("paneId")).toString()));
            QVERIFY(!e.value(QStringLiteral("state")).toString().isEmpty());
            QVERIFY(e.value(QStringLiteral("meta")).toObject().contains(QStringLiteral("startedAtMs")));
        }
        QCOMPARE(headless, kWorkers);
        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        const QVariantList reopen = store.reconcileOrphanSessions({}, sock, true).value(QStringLiteral("sessions")).toList();
        for (const QVariant& v : reopen) QVERIFY(!panes.contains(v.toMap().value(QStringLiteral("paneId")).toString()));
        again.detach();

        QString sid;
        for (auto it = snapSessions.begin(); it != snapSessions.end(); ++it)
            if (it.value().toObject().value(QStringLiteral("paneId")).toString() == panes[0]) sid = it.key();
        QVERIFY(!sid.isEmpty());
        auto isHeadless = [&] {
            QJsonArray listed;
            if (!DaemonPty::listSessions(listed, sock)) return false;
            for (const QJsonValue& v : listed)
                if (v.toObject().value(QStringLiteral("sessionId")).toString() == sid)
                    return v.toObject().value(QStringLiteral("meta")).toObject().value(QStringLiteral("headless")).toBool();
            return false;
        };

        // The agent view attaches only to show it (keepHeadless): typing
        // reaches the worker, and once the view detaches the session is
        // still headless, so it stays in the inbox and out of the tabs.
        {
            DaemonPty viewer;
            viewer.setKeepHeadless(true);
            QVERIFY2(viewer.attach(sid, 100, 30, 0, 0), qPrintable(viewer.lastError()));
            QVERIFY(isHeadless());
            viewer.write(QByteArrayLiteral("from the view\n"));
            QTRY_VERIFY_WITH_TIMEOUT(screen(workers[0]).contains(QStringLiteral("got:from the view")), 5000);
        }
        QVERIFY(isHeadless());
        const QVariantList reopenAfterView =
            store.reconcileOrphanSessions({}, sock, true).value(QStringLiteral("sessions")).toList();
        for (const QVariant& v : reopenAfterView) QVERIFY(v.toMap().value(QStringLiteral("paneId")).toString() != panes[0]);

        // Opening one in a pane (an attach without keepHeadless: the view's
        // "Keep as tab") makes it an ordinary session again.
        {
            DaemonPty opener;
            QVERIFY2(opener.attach(sid, 80, 24, 0, 0), qPrintable(opener.lastError()));
        }
        QVERIFY(!isHeadless());
        leadPty.closeSession();
    }

    // --- checks for headless workers -----------------------------------------------

    static void wire(HeadlessChecksRig& rig) {
        rig.ipc = [&rig](const QJsonObject& r) { return sendIpcSync(rig.ctrl, r, 15000); };
    }

    // pane_list from cortlandd (protocol §13.3): a lead of an open task
    // carries `leads`, its worker `task`, `worker`, `role`, `task_status`;
    // a done task's lead carries nothing.
    void paneListShowsTaskLeadsAndWorkers() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        DaemonControlClient win;
        QVERIFY2(win.attach(rig.sock, rig.ctrl, false, 3000), qPrintable(win.lastError()));
        auto detach = qScopeGuard([&] { win.detach(); });
        auto killAll = qScopeGuard([&] { DaemonPty::killAllSessions(rig.sock); });

        const QString leadPane = QStringLiteral("5eadbeef-0000-4000-8000-000000000001");
        const QString workerPane = QStringLiteral("5eadbeef-0000-4000-8000-000000000002");
        const QString donePane = QStringLiteral("5eadbeef-0000-4000-8000-000000000003");
        std::vector<std::unique_ptr<DaemonPty>> ptys;
        for (const QString& pane : {leadPane, workerPane, donePane}) {
            auto pty = std::make_unique<DaemonPty>();
            pty->setWindowToken(win.windowToken());
            pty->setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), pane}, {QStringLiteral("cwd"), rig.repo}});
            QVERIFY2(pty->start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 120")},
                                rig.repo, {}, 80, 24, 0, 0),
                     qPrintable(pty->lastError()));
            ptys.push_back(std::move(pty));
        }

        taskboard::Task open;
        open.id = QStringLiteral("tlead");
        open.leadPane = leadPane;
        open.file = rig.dir.filePath(QStringLiteral("tlead.md"));
        open.created = QDateTime::currentDateTimeUtc();
        taskboard::Worker w;
        w.id = QStringLiteral("tlead.1");
        w.role = QStringLiteral("builder");
        w.paneId = workerPane;
        w.status = QStringLiteral("working");
        open.workers << w;
        taskboard::Task done;
        done.id = QStringLiteral("tdone");
        done.leadPane = donePane;
        done.file = rig.dir.filePath(QStringLiteral("tdone.md"));
        done.created = open.created;
        done.done = true;
        QMetaObject::invokeMethod(rig.daemon->server, [&] {
            rig.daemon->server->insertTaskForTest(open);
            rig.daemon->server->insertTaskForTest(done);
        }, Qt::BlockingQueuedConnection);

        QHash<QString, QJsonObject> byPane;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            byPane.clear();
            const QJsonObject r = rig.ipc({{QStringLiteral("action"), QStringLiteral("pane_list")}});
            for (const QJsonValue& v : r.value(QStringLiteral("result")).toObject().value(QStringLiteral("panes")).toArray())
                byPane.insert(v.toObject().value(QStringLiteral("pane_id")).toString(), v.toObject());
            return byPane.contains(leadPane) && byPane.contains(workerPane) && byPane.contains(donePane);
        }()), 5000);
        QCOMPARE(byPane[leadPane].value(QStringLiteral("leads")).toString(), QStringLiteral("tlead"));
        QVERIFY(!byPane[leadPane].contains(QStringLiteral("worker")));
        QCOMPARE(byPane[workerPane].value(QStringLiteral("task")).toString(), QStringLiteral("tlead"));
        QCOMPARE(byPane[workerPane].value(QStringLiteral("worker")).toString(), QStringLiteral("tlead.1"));
        QCOMPARE(byPane[workerPane].value(QStringLiteral("role")).toString(), QStringLiteral("builder"));
        QCOMPARE(byPane[workerPane].value(QStringLiteral("task_status")).toString(), QStringLiteral("working"));
        QVERIFY(!byPane[workerPane].contains(QStringLiteral("leads")));
        QVERIFY(!byPane[donePane].contains(QStringLiteral("leads")));
    }

    // Accepting a queue item closes its worker's pane, and its tab when it's
    // the tab's last (the queue's shell was closed): cortlandd asks the window
    // with close_tab, which a window otherwise refuses for a last pane. And
    // the panel, naming that pane once Accept removed its worktree, gets the
    // queue's own list rather than "Invalid arguments".
    void queueAcceptClosesWorkerPaneWithItsTab() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.write(QStringLiteral("config.toml"), "[queue]\nenabled = true\n");
        QVERIFY(rig.listen());

        DaemonControlClient win;
        QVERIFY2(win.attach(rig.sock, rig.ctrl, false, 3000), qPrintable(win.lastError()));
        auto detach = qScopeGuard([&] { win.detach(); });
        QList<QJsonObject> forwarded;
        QObject::connect(&win, &DaemonControlClient::forwardRequest, &win,
                         [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                             forwarded << req;
                             win.sendForwardResponse(reqId, QJsonObject{{QStringLiteral("ok"), true}});
                         });

        // The worker's session, open in the window.
        const QString workerPane = QStringLiteral("4bdeee50-b73d-4274-a640-e9004d48c047");
        DaemonPty worker;
        worker.setWindowToken(win.windowToken());
        worker.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), workerPane}, {QStringLiteral("cwd"), rig.repo}});
        QVERIFY2(worker.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 120")}, rig.repo,
                              {}, 80, 24, 0, 0),
                 qPrintable(worker.lastError()));

        // Its task, led by the queue, and the item in review.
        const QString root = QFileInfo(rig.repo).canonicalFilePath();
        taskboard::Task t;
        t.id = QStringLiteral("tqacc");
        t.title = QStringLiteral("Queue qacce: accept me");
        t.leadPane = QStringLiteral("queue:") + root;
        t.file = rig.dir.filePath(QStringLiteral("tqacc.md"));
        t.created = QDateTime::currentDateTimeUtc();
        taskboard::Worker w;
        w.id = QStringLiteral("tqacc.1");
        w.paneId = workerPane;
        w.status = QStringLiteral("reported");
        t.workers << w;
        QMetaObject::invokeMethod(rig.daemon->server, [&] { rig.daemon->server->insertTaskForTest(t); },
                                  Qt::BlockingQueuedConnection);
        queue::Item it;
        it.id = QStringLiteral("qacce");
        it.title = QStringLiteral("accept me");
        it.state = queue::State::Review;
        it.task = t.id;
        it.workerId = w.id;
        it.branch = QStringLiteral("queue/qacce-accept-me");
        it.base = QStringLiteral("main");
        it.worktree = rig.dir.filePath(QStringLiteral("repo.worktrees/gone"));
        QString error;
        QVERIFY(QDir().mkpath(queue::queueDir(root)));
        QVERIFY2(queue::saveItem(queue::queueDir(root), it, &error), qPrintable(error));

        // The panel, focused on the worker whose folder is gone.
        const QJsonObject listed = rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")},
                                            {QStringLiteral("cwd"), it.worktree},
                                            {QStringLiteral("pane_id"), workerPane}});
        QVERIFY2(listed.value(QStringLiteral("ok")).toBool(), qPrintable(listed.value(QStringLiteral("error")).toString()));
        QCOMPARE(QFileInfo(listed.value(QStringLiteral("result")).toObject().value(QStringLiteral("root")).toString())
                     .canonicalFilePath(),
                 root);

        const QJsonObject accepted = rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_accept")},
                                              {QStringLiteral("id"), it.id},
                                              {QStringLiteral("cwd"), root}});
        QVERIFY2(accepted.value(QStringLiteral("ok")).toBool(),
                 qPrintable(accepted.value(QStringLiteral("error")).toString()));
        auto closeAsked = [&] {
            for (const QJsonObject& r : forwarded)
                if (r.value(QStringLiteral("action")).toString() == QLatin1String("pane_close") &&
                    r.value(QStringLiteral("pane_id")).toString() == workerPane)
                    return r;
            return QJsonObject();
        };
        QTRY_VERIFY_WITH_TIMEOUT(!closeAsked().isEmpty(), 5000);
        QVERIFY(closeAsked().value(QStringLiteral("close_tab")).toBool());
        DaemonPty::killAllSessions(rig.sock);
    }

    // Accept & start next left a dead "Queue · <repo>" tab: when the worker
    // finished a turn, the window split a changes pane beside it showing that
    // turn ([changes] show_on_agent_done = "split"). Accept closed the
    // worker's pane, but the changes pane kept the tab open, bound to the
    // worktree Accept then removed. In the real window: the worker (and its
    // reviewer, when it's still there) and the changes pane all go, and so
    // does the tab; the window's first tab stays. Their sessions end too
    // (cortlandd dropped a Kill that came in one read with the window's
    // hang-up, so the worker's shell often outlived its closed pane).
    void queueAcceptClosesTheWorkersTabWithItsChangesPane_data() {
        QTest::addColumn<bool>("reviewer");
        QTest::addColumn<bool>("follows");  // the changes pane follows the worker
        QTest::newRow("worker alone") << false << true;
        QTest::newRow("reviewer still there") << true << true;
        // One the person opened, following no one, stays: so does its tab.
        QTest::newRow("person's changes pane") << false << false;
    }
    void queueAcceptClosesTheWorkersTabWithItsChangesPane() {
        QFETCH(bool, reviewer);
        QFETCH(bool, follows);
        const QString guiBin = findBuiltCortlandGuiBin();
        if (guiBin.isEmpty()) QSKIP("built cortland GUI binary not found");
        HeadlessChecksRig rig;
        wire(rig);
        rig.write(QStringLiteral("config.toml"),
                  "[queue]\nenabled = true\n\n[behavior]\nconfirm_close = false\nrestore_session = false\n");
        QVERIFY(rig.listen());
        const QString root = QFileInfo(rig.repo).canonicalFilePath();
        QVERIFY(QDir().mkpath(rig.dir.filePath(QStringLiteral("repo.worktrees/qtabx"))));
        const QString wt = QFileInfo(rig.dir.filePath(QStringLiteral("repo.worktrees/qtabx"))).canonicalFilePath();
        QVERIFY(QDir().mkpath(rig.dir.filePath(QStringLiteral("home"))));
        rig.write(QStringLiteral("home/.bashrc"), ": # the test's\n");

        // The queue's tab as the window makes it: the worker, the reviewer
        // split below it, and the changes pane showing the worker's turn.
        // Then each tab's panes, as JSON, until the test is done.
        const QString first = QStringLiteral("paneLayout.panes(currentGrid.tree)[0]");
        QByteArray script = "sleep 2500\n";
        script += QStringLiteral("eval win.openTab(null, \"%1\", \"\")\nsleep 1500\n").arg(wt).toUtf8();
        if (reviewer)
            script += QStringLiteral("eval currentGrid.splitPane(%1, \"column\", newPaneId(), \"%2\", [], false)\nsleep 1000\n")
                          .arg(first, wt)
                          .toUtf8();
        script += QStringLiteral("eval currentGrid.splitWithChanges(%1, \"row\", newPaneId(), \"%2\", "
                                 "{ followedPane: %3 }, false)\n")
                      .arg(first, wt, follows ? first : QStringLiteral("\"\""))
                      .toUtf8();
        const QByteArray dump =
            "eval 'TABS ' + JSON.stringify(Array.from({ length: grids.count }, (_, i) => grids.itemAt(i)).map(g => "
            "paneLayout.panes(g.tree).map(id => ({ id: id, kind: g.views[id] ? (g.views[id].isTerminal ? 'terminal' "
            ": g.views[id].isChangesPane ? 'changes' : 'other') : 'none' }))))\n";
        for (int i = 0; i < 120; ++i) script += dump + "sleep 250\n";
        rig.write(QStringLiteral("script.txt"), script);

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const QString& key : env.keys())
            if (key.startsWith(QLatin1String("CORTLAND_"))) env.remove(key);
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("QT_QPA_PLATFORMTHEME"), QString());
        env.insert(QStringLiteral("QT_FORCE_STDERR_LOGGING"), QStringLiteral("1"));
        env.insert(QStringLiteral("CORTLAND_SKIP_AGENT_REFRESH"), QStringLiteral("1"));
        env.insert(QStringLiteral("CORTLAND_CONFIG_FILE"), rig.dir.filePath(QStringLiteral("config.toml")));
        env.insert(QStringLiteral("CORTLAND_SOCKET_PATH"), rig.ctrl);
        env.insert(QStringLiteral("CORTLAND_DAEMON_SOCKET"), rig.sock);
        // The rig's cortlandd as the window's own build: no takeover.
        env.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), cortlandd::buildId());
        env.insert(QStringLiteral("HOME"), rig.dir.filePath(QStringLiteral("home")));
        env.insert(QStringLiteral("XDG_STATE_HOME"), rig.dir.filePath(QStringLiteral("state")));
        QProcess gui;
        gui.setProcessEnvironment(env);
        gui.setProcessChannelMode(QProcess::MergedChannels);
        QByteArray out;
        connect(&gui, &QProcess::readyRead, this, [&] { out += gui.readAll(); });
        gui.start(guiBin, {QStringLiteral("--script"), rig.dir.filePath(QStringLiteral("script.txt"))});
        QVERIFY2(gui.waitForStarted(5000), qPrintable(gui.errorString()));
        auto stop = qScopeGuard([&] {
            if (gui.state() != QProcess::NotRunning) {
                gui.kill();
                gui.waitForFinished(3000);
            }
            DaemonPty::killAllSessions(rig.sock);
        });
        // The latest dump: each tab, its panes' ids and kinds.
        auto tabs = [&] {
            const int at = int(out.lastIndexOf("=> TABS "));
            if (at < 0) return QJsonArray();
            const int end = int(out.indexOf('\n', at));
            return QJsonDocument::fromJson(out.mid(at + 8, end < 0 ? -1 : end - at - 8)).array();
        };
        auto kinds = [](const QJsonValue& tab) {
            QStringList k;
            for (const QJsonValue& p : tab.toArray()) k << p.toObject().value(QStringLiteral("kind")).toString();
            k.sort();
            return k.join(QLatin1Char(','));
        };
        const QString queueTab = reviewer ? QStringLiteral("changes,terminal,terminal") : QStringLiteral("changes,terminal");
        QTRY_VERIFY2_WITH_TIMEOUT(tabs().size() == 2 && kinds(tabs().at(1)) == queueTab, out.right(2000).constData(), 30000);
        QString workerPane, reviewerPane;
        for (const QJsonValue& p : tabs().at(1).toArray()) {
            const QJsonObject o = p.toObject();
            if (o.value(QStringLiteral("kind")).toString() != QLatin1String("terminal")) continue;
            (workerPane.isEmpty() ? workerPane : reviewerPane) = o.value(QStringLiteral("id")).toString();
        }
        // Their sessions, in cortlandd.
        auto live = [&](const QString& pane) {
            bool on = false;
            QMetaObject::invokeMethod(rig.daemon->server, [&] { on = rig.daemon->server->paneLiveForTest(pane); },
                                      Qt::BlockingQueuedConnection);
            return on;
        };
        // Not there: the window's sessions, and its log (a takeover, a failed attach).
        auto sessions = [&] {
            QJsonArray list;
            DaemonPty::listSessions(list, rig.sock);
            return QString::fromUtf8(QJsonDocument(list).toJson(QJsonDocument::Compact) + "\n" +
                                     rig.read(QStringLiteral("state/cortland/cortlandd.log")).right(2000));
        };
        QTRY_VERIFY2_WITH_TIMEOUT(live(workerPane) && (!reviewer || live(reviewerPane)), qPrintable(sessions()), 10000);

        taskboard::Task t;
        t.id = QStringLiteral("tqtab");
        t.title = QStringLiteral("Queue qtabx: accept me");
        t.leadPane = QStringLiteral("queue:") + root;
        t.file = rig.dir.filePath(QStringLiteral("tqtab.md"));
        t.created = QDateTime::currentDateTimeUtc();
        taskboard::Worker w;
        w.id = QStringLiteral("tqtab.1");
        w.paneId = workerPane;
        w.status = QStringLiteral("reported");
        t.workers << w;
        if (reviewer) {
            taskboard::Worker rw;
            rw.id = QStringLiteral("tqtab.2");
            rw.role = QStringLiteral("reviewer");
            rw.paneId = reviewerPane;
            rw.status = QStringLiteral("reviewed");
            t.workers << rw;
        }
        QMetaObject::invokeMethod(rig.daemon->server, [&] { rig.daemon->server->insertTaskForTest(t); },
                                  Qt::BlockingQueuedConnection);
        queue::Item it;
        it.id = QStringLiteral("qtabx");
        it.title = QStringLiteral("accept me");
        it.state = queue::State::Review;
        it.task = t.id;
        it.workerId = w.id;
        it.branch = QStringLiteral("queue/qtabx-accept-me");
        it.base = QStringLiteral("main");
        it.worktree = wt;
        QString error;
        QVERIFY(QDir().mkpath(queue::queueDir(root)));
        QVERIFY2(queue::saveItem(queue::queueDir(root), it, &error), qPrintable(error));

        const QJsonObject accepted = rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_accept")},
                                              {QStringLiteral("id"), it.id},
                                              {QStringLiteral("cwd"), root}});
        QVERIFY2(accepted.value(QStringLiteral("ok")).toBool(),
                 qPrintable(accepted.value(QStringLiteral("error")).toString()));
        if (follows) {
            // The queue's tab is gone, changes pane and all; the first tab stays.
            QTRY_VERIFY2_WITH_TIMEOUT(tabs().size() == 1, out.right(2000).constData(), 10000);
            QCOMPARE(kinds(tabs().at(0)), QStringLiteral("terminal"));
        } else {
            // The worker goes; the person's changes pane keeps its tab.
            QTRY_VERIFY2_WITH_TIMEOUT(tabs().size() == 2 && kinds(tabs().at(1)) == QLatin1String("changes"),
                                      out.right(2000).constData(), 10000);
        }
        // Their sessions end (a loaded machine can take a while to reap them).
        QTRY_VERIFY2_WITH_TIMEOUT(!live(workerPane) && (!reviewer || !live(reviewerPane)), qPrintable(sessions()), 15000);
    }

    // A blocked item's question comes back whole from queue_show (its
    // "question"), though the reason is cut short: a long question of several
    // numbered points, the latest one the worker asked.
    void queueShowReturnsTheWholeQuestion() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.write(QStringLiteral("config.toml"), "[queue]\nenabled = true\n");
        QVERIFY(rig.listen());

        QString question = QStringLiteral("Before I go on, I need you to decide:\n\n");
        for (int i = 1; i <= 8; ++i)
            question += QStringLiteral("%1. **Point %1**: keep `thing%1` as it is, or move it to the new layout the "
                                       "spec describes?\n").arg(i);
        question += QStringLiteral("\nWhich for each?");
        QVERIFY(question.size() > 500);

        const QString root = QFileInfo(rig.repo).canonicalFilePath();
        taskboard::Task t;
        t.id = QStringLiteral("tqask");
        t.title = QStringLiteral("Queue qfk3m: ask me");
        t.leadPane = QStringLiteral("queue:") + root;
        t.file = rig.dir.filePath(QStringLiteral("tqask.md"));
        t.created = QDateTime::currentDateTimeUtc();
        taskboard::Worker w;
        w.id = QStringLiteral("tqask.1");
        w.status = QStringLiteral("waiting on lead");
        t.workers << w;
        const QDateTime at = QDateTime::currentDateTimeUtc();
        t.log << taskboard::Entry{at, QStringLiteral("tqask.1"), QString(), QStringLiteral("question"),
                                  QStringLiteral("An earlier question, answered.")};
        t.log << taskboard::Entry{at, QStringLiteral("tqask.1"), QString(), QStringLiteral("question"), question};
        QMetaObject::invokeMethod(rig.daemon->server, [&] { rig.daemon->server->insertTaskForTest(t); },
                                  Qt::BlockingQueuedConnection);
        queue::Item it;
        it.id = QStringLiteral("qfk3m");
        it.title = QStringLiteral("ask me");
        it.state = queue::State::Blocked;
        it.task = t.id;
        it.workerId = w.id;
        it.reason = queue::shortReason(question);
        QString error;
        QVERIFY(QDir().mkpath(queue::queueDir(root)));
        QVERIFY2(queue::saveItem(queue::queueDir(root), it, &error), qPrintable(error));

        const QJsonObject shown = rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_show")},
                                           {QStringLiteral("id"), it.id},
                                           {QStringLiteral("cwd"), root}});
        QVERIFY2(shown.value(QStringLiteral("ok")).toBool(), qPrintable(shown.value(QStringLiteral("error")).toString()));
        const QJsonObject item = shown.value(QStringLiteral("result")).toObject().value(QStringLiteral("item")).toObject();
        QCOMPARE(item.value(QStringLiteral("blocked_kind")).toString(), QStringLiteral("question"));
        QCOMPARE(item.value(QStringLiteral("question")).toString(), question);
        const QString reason = item.value(QStringLiteral("reason")).toString();
        QVERIFY(reason.size() <= 500 && reason.endsWith(QChar(0x2026)));

        // Not blocked on that question any more (another reason): no question.
        it.reason = QStringLiteral("usage limit: You've hit your limit");
        QVERIFY2(queue::saveItem(queue::queueDir(root), it, &error), qPrintable(error));
        const QJsonObject limited = rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_show")},
                                             {QStringLiteral("id"), it.id},
                                             {QStringLiteral("cwd"), root}});
        QVERIFY(!limited.value(QStringLiteral("result")).toObject().value(QStringLiteral("item")).toObject()
                     .contains(QStringLiteral("question")));
    }

    // The runner's task for an item carries the item and its repository as
    // fields (task_status's queue_item and queue_root, and the task file),
    // so nothing has to read them from its title.
    void queueTaskCarriesItsItemAndRoot() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.write(QStringLiteral("config.toml"), "[queue]\nenabled = true\nworker = \"sh\"\n");
        QVERIFY(rig.listen());

        DaemonControlClient win;
        QVERIFY2(win.attach(rig.sock, rig.ctrl, false, 3000), qPrintable(win.lastError()));
        auto detach = qScopeGuard([&] { win.detach(); });
        // The window opens the worker's pane (its session) and answers the
        // rest.
        QueueWindow panes(win, rig.repo);
        auto cleanup = qScopeGuard([&] { DaemonPty::killAllSessions(rig.sock); });

        const QString root = QFileInfo(rig.repo).canonicalFilePath();
        const QString qdir = queue::queueDir(root);
        queue::Item it;
        it.id = QStringLiteral("qfab7");
        it.title = QStringLiteral("field me");
        it.state = queue::State::Ready;
        QString error;
        QVERIFY(QDir().mkpath(qdir));
        QVERIFY2(queue::saveItem(qdir, it, &error), qPrintable(error));

        const QJsonObject started = rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_start")},
                                             {QStringLiteral("cwd"), root}});
        QVERIFY2(started.value(QStringLiteral("ok")).toBool(), qPrintable(started.value(QStringLiteral("error")).toString()));

        auto taskId = [&] {
            const auto item = queue::loadItem(qdir, it.id);
            return item ? item->task : QString();
        };
        QTRY_VERIFY_WITH_TIMEOUT(!taskId().isEmpty(), 15000);

        const QJsonObject shown = rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                           {QStringLiteral("task"), taskId()}});
        QVERIFY2(shown.value(QStringLiteral("ok")).toBool(), qPrintable(shown.value(QStringLiteral("error")).toString()));
        const QJsonObject task = shown.value(QStringLiteral("result")).toObject();
        QCOMPARE(task.value(QStringLiteral("queue_item")).toString(), it.id);
        QCOMPARE(task.value(QStringLiteral("queue_root")).toString(), root);

        // In its file too, for a daemon that loads it after a restart.
        QFile f(task.value(QStringLiteral("file")).toString());
        QVERIFY(f.open(QIODevice::ReadOnly));
        const auto parsed = taskboard::parse(QString::fromUtf8(f.readAll()));
        QVERIFY(parsed);
        QCOMPARE(parsed->queueItem, it.id);
    }

    // --- the reviewer (docs/queue.md, "The reviewer") ----------------------------------

    // Checks pass: a reviewer starts below the item's worker with its brief.
    // Only its pane gives the verdict (not the worker's, not a pane-less
    // caller); in suggest mode the verdict is recorded on the item, in its
    // reviews and task file, and left for you (a needs-you event), and the
    // reviewer's pane closes.
    void queueReviewerSuggestsItsVerdict() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.verdict("send_back", "The empty case isn't handled: add it and a test.");
        r.add(QStringLiteral("qrevb"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qrevb"))->verdict == QLatin1String("send_back"), 30000);

        const queue::Item it = *r.item(QStringLiteral("qrevb"));
        QCOMPARE(it.state, queue::State::Review);
        QCOMPARE(it.checks, QStringLiteral("pass"));
        QCOMPARE(it.reviewRound, 1);
        QCOMPARE(it.verdictText, QStringLiteral("The empty case isn't handled: add it and a test."));
        QVERIFY(it.reviewer.startsWith(it.task + QLatin1Char('.')));
        QVERIFY(it.reviewer != it.workerId);

        // Below the worker, in the item's task, with the reviewer's brief.
        const QList<QJsonObject> splits = r.reviewerSplits();
        QCOMPARE(splits.size(), 1);
        const QString workerPane = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                                {QStringLiteral("task"), it.task}})
                                       .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers"))
                                       .toArray().first().toObject().value(QStringLiteral("pane_id")).toString();
        QVERIFY(!workerPane.isEmpty());
        QCOMPARE(splits.first().value(QStringLiteral("pane_id")).toString(), workerPane);
        QCOMPARE(splits.first().value(QStringLiteral("direction")).toString(), QStringLiteral("down"));
        QCOMPARE(splits.first().value(QStringLiteral("worktree")).toString(), it.branch);
        const QString brief = QString::fromUtf8(r.q.rig.read(QStringLiteral("brief-qrevb.txt")));
        QVERIFY2(brief.contains(QStringLiteral("git diff main...%1").arg(it.branch)), qPrintable(brief.left(400)));
        QVERIFY(brief.contains(QStringLiteral("cortland-ctl queue verdict qrevb")));
        QVERIFY(brief.contains(QStringLiteral("Don't go by the worker's report")));

        // Not from the worker's pane, nor from no pane at all.
        QVERIFY2(r.q.rig.read(QStringLiteral("worker-verdict.out")).contains("only from the pane of qrevb's reviewer"),
                 r.q.rig.read(QStringLiteral("worker-verdict.out")).constData());
        const QJsonObject outside = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_verdict")},
                                                 {QStringLiteral("id"), QStringLiteral("qrevb")},
                                                 {QStringLiteral("verdict"), QStringLiteral("accept")},
                                                 {QStringLiteral("text"), QStringLiteral("Fine.")}});
        QVERIFY(!outside.value(QStringLiteral("ok")).toBool());
        QVERIFY(r.q.rig.read(QStringLiteral("verdict.out")).contains("for_you"));

        // Its history, whole, with what the runner did.
        const QJsonArray reviews = r.show(QStringLiteral("qrevb")).value(QStringLiteral("reviews")).toArray();
        QCOMPARE(reviews.size(), 1);
        const QJsonObject e = reviews.first().toObject();
        QCOMPARE(e.value(QStringLiteral("round")).toInt(), 1);
        QCOMPARE(e.value(QStringLiteral("verdict")).toString(), QStringLiteral("send_back"));
        QCOMPARE(e.value(QStringLiteral("action")).toString(), QStringLiteral("for_you"));
        QCOMPARE(e.value(QStringLiteral("mode")).toString(), QStringLiteral("suggest"));
        QCOMPARE(e.value(QStringLiteral("text")).toString(), it.verdictText);
        // In the task file: the review's start and its verdict with its reasons.
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(QStringLiteral("qrevb")).contains(QStringLiteral("Verdict, review 1 (review: suggest): send it back.")), 5000);
        QVERIFY(r.taskFile(QStringLiteral("qrevb")).contains(QStringLiteral("The empty case isn't handled")));
        QVERIFY(r.taskFile(QStringLiteral("qrevb")).contains(QStringLiteral("| reviewer |")));
        // Yours to act on: a needs-you event of kind review.
        auto needsReview = [&] {
            for (const QJsonObject& ev : r.events)
                if (ev.value(QStringLiteral("needs")).toObject().value(QStringLiteral("kind")).toString() == QLatin1String("review"))
                    return true;
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(needsReview(), 5000);
        // The reviewer's pane closes; the worker's stays for Send back.
        const QString reviewerPane = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                                  {QStringLiteral("task"), it.task}})
                                         .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers"))
                                         .toArray().at(1).toObject().value(QStringLiteral("pane_id")).toString();
        QVERIFY(!reviewerPane.isEmpty() && reviewerPane != workerPane);
        auto closed = [&](const QString& pane) {
            for (const QJsonObject& c : r.q.window->requests(QStringLiteral("pane_close")))
                if (c.value(QStringLiteral("pane_id")).toString() == pane) return true;
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(closed(reviewerPane), 5000);
        QVERIFY(!closed(workerPane));
    }

    // The item's evidence folder (reports/<id>/): made as its run starts,
    // named in the worker's brief and mounted read-write in its sandbox (with
    // nothing more of the main checkout than that and the task folder, read
    // only), named in the reviewer's brief and mounted read-only in its; and
    // queue_show lists what's in it.
    void queueEvidenceFolderForWorkerAndReviewer() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.verdict("accept", "Fine.");
        const QString allowed = r.q.rig.dir.filePath(QStringLiteral("allowed"));
        QVERIFY(QDir().mkpath(allowed));
        r.add(QStringLiteral("qevd2"));
        auto it0 = r.item(QStringLiteral("qevd2"));
        it0->sandboxAllow = {allowed};
        QVERIFY(queue::saveItem(r.q.qdir, *it0));
        r.approve(*it0);
        const QString evidence = queue::evidenceDir(r.q.qdir, QStringLiteral("qevd2"));
        QCOMPARE(evidence, r.q.qdir + QStringLiteral("/reports/qevd2"));
        QVERIFY(!QFileInfo::exists(evidence));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(QStringLiteral("qevd2"))->verdict.isEmpty(), 30000);
        QVERIFY(QFileInfo(evidence).isDir());

        const QString tasks = taskboard::tasksDir(r.q.root, r.q.root);
        auto strings = [](const QJsonValue& v) {
            QStringList out;
            for (const QJsonValue& x : v.toArray()) out << x.toString();
            return out;
        };
        QJsonObject workerSplit;
        for (const QJsonObject& sp : r.q.splits())
            if (QJsonDocument(sp.value(QStringLiteral("command")).toArray()).toJson().contains("worker.sh")) workerSplit = sp;
        QVERIFY(!workerSplit.isEmpty());
        QCOMPARE(strings(workerSplit.value(QStringLiteral("sandbox_rw"))), (QStringList{allowed, evidence}));
        QCOMPARE(strings(workerSplit.value(QStringLiteral("sandbox_ro"))), QStringList{tasks});
        const QString workerBrief = strings(workerSplit.value(QStringLiteral("command"))).join(QLatin1Char(' '));
        QVERIFY2(workerBrief.contains(QStringLiteral("other evidence of your work in ") + evidence), qPrintable(workerBrief.right(1500)));

        const QList<QJsonObject> reviewers = r.reviewerSplits();
        QCOMPARE(reviewers.size(), 1);
        QCOMPARE(strings(reviewers.first().value(QStringLiteral("sandbox_ro"))), (QStringList{tasks, evidence}));
        QVERIFY(strings(reviewers.first().value(QStringLiteral("sandbox_rw"))).isEmpty());
        const QString brief = QString::fromUtf8(r.q.rig.read(QStringLiteral("brief-qevd2.txt")));
        QVERIFY2(brief.contains(QStringLiteral("evidence are in ") + evidence), qPrintable(brief.left(1500)));

        // queue_show: nothing until there's a file; then each one.
        QVERIFY(!r.show(QStringLiteral("qevd2")).contains(QStringLiteral("evidence")));
        QFile shot(evidence + QStringLiteral("/after.png"));
        QVERIFY(shot.open(QIODevice::WriteOnly));
        shot.write("png!");
        shot.close();
        const QJsonArray listed = r.show(QStringLiteral("qevd2")).value(QStringLiteral("evidence")).toArray();
        QCOMPARE(listed.size(), 1);
        const QJsonObject e = listed.first().toObject();
        QCOMPARE(e.value(QStringLiteral("path")).toString(), shot.fileName());
        QCOMPARE(e.value(QStringLiteral("name")).toString(), QStringLiteral("after.png"));
        QCOMPARE(e.value(QStringLiteral("kind")).toString(), QStringLiteral("image"));
        QCOMPARE(e.value(QStringLiteral("size")).toInt(), 4);
    }

    // Stack ready (docs/queue.md): accepting a stack's last phase raises one
    // stack_ready needs event and queue_list's stacks[].ready (each phase's
    // sign-off and who accepted it, the fix items, the branch for one PR);
    // nothing else raises it again. Dismiss persists in the stack file, past a
    // restart, until a fix accepted later moves the branch. Open diff checks
    // the branch out; Open PR names GitHub's page (never pushing), or the open PR.
    // A loose item accepted: its own Ready for PR card (a stack of one in
    // queue_list's stacks, loose: true), Open PR pushes and creates its PR,
    // Dismiss records pr_dismissed; merged into main, the card goes.
    void queueLooseItemReadyForPr() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        auto ipc = [&](const char* action, const QString& id) {
            return q.rig.ipc({{QStringLiteral("action"), QString::fromLatin1(action)}, {QStringLiteral("id"), id},
                              {QStringLiteral("cwd"), q.root}});
        };
        auto looseOf = [&]() {
            const QJsonObject res = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")}, {QStringLiteral("cwd"), q.root}})
                                        .value(QStringLiteral("result")).toObject();
            for (const QJsonValue& v : res.value(QStringLiteral("stacks")).toArray())
                if (v.toObject().value(QStringLiteral("id")).toString() == QLatin1String("qlone"))
                    return v.toObject();
            return QJsonObject();
        };
        const QString tree = QString::fromUtf8(q.rig.git({QStringLiteral("rev-parse"), QStringLiteral("main^{tree}")})).trimmed();
        const QString c = QString::fromUtf8(q.rig.git({QStringLiteral("commit-tree"), tree, QStringLiteral("-p"), QStringLiteral("main"),
                                                       QStringLiteral("-m"), QStringLiteral("lone")})).trimmed();
        q.rig.git({QStringLiteral("branch"), QStringLiteral("queue/qlone-x"), c});
        queue::Item it;
        it.id = QStringLiteral("qlone");
        it.title = QStringLiteral("Idle workers");
        it.state = queue::State::Review;
        it.branch = QStringLiteral("queue/qlone-x");
        it.base = QStringLiteral("main");
        it.verdict = QStringLiteral("accept");
        it.verdictText = QStringLiteral("All covered.");
        QVERIFY(queue::saveItem(q.qdir, it));
        QVERIFY(looseOf().isEmpty());  // in review: no card yet
        QVERIFY(!ipc("queue_stack_pr", QStringLiteral("qlone")).value(QStringLiteral("ok")).toBool());
        it.state = queue::State::Done;
        it.acceptedBy = QStringLiteral("you");
        QVERIFY(queue::saveItem(q.qdir, it));
        QJsonObject card = looseOf();
        QVERIFY(card.value(QStringLiteral("loose")).toBool());
        QCOMPARE(card.value(QStringLiteral("title")).toString(), QStringLiteral("Idle workers"));
        const QJsonObject ready = card.value(QStringLiteral("ready")).toObject();
        QCOMPARE(ready.value(QStringLiteral("branch")).toString(), QStringLiteral("queue/qlone-x"));
        QCOMPARE(ready.value(QStringLiteral("base")).toString(), QStringLiteral("main"));
        QCOMPARE(ready.value(QStringLiteral("phases")).toArray()[0].toObject().value(QStringLiteral("label")).toString(),
                 QStringLiteral("Idle workers"));

        // Open PR: pushed, then created with a fake gh.
        const QString bin = q.rig.dir.filePath(QStringLiteral("bin"));
        q.rig.write(QStringLiteral("bin/gh"),
                    "#!/bin/sh\nd=$(dirname \"$0\")\necho \"$*\" >> \"$d/gh.log\"\n"
                    "case \"$1 $2\" in\n"
                    "  'pr view') echo 'no pull requests found' >&2; exit 1;;\n"
                    "  'pr create') echo 'https://github.com/o/r/pull/9';;\n"
                    "  *) exit 1;;\nesac\n");
        QFile(bin + QStringLiteral("/gh")).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        const QByteArray oldPath = qgetenv("PATH");
        qputenv("PATH", bin.toUtf8() + ":" + oldPath);
        auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
        const QString origin = q.rig.dir.filePath(QStringLiteral("origin.git"));
        QProcess::execute(QStringLiteral("git"), {QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("--bare"), origin});
        q.rig.git({QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"), origin});
        const QJsonObject pr = ipc("queue_stack_pr", QStringLiteral("qlone"));
        QVERIFY2(pr.value(QStringLiteral("ok")).toBool(), qPrintable(pr.value(QStringLiteral("error")).toString()));
        QCOMPARE(pr.value(QStringLiteral("result")).toObject().value(QStringLiteral("url")).toString(),
                 QStringLiteral("https://github.com/o/r/pull/9"));
        {
            const QByteArray log = q.rig.read(QStringLiteral("bin/gh.log"));
            QVERIFY2(log.contains("pr create --base main --head queue/qlone-x --title Idle workers --body "), log.constData());
        }
        QVERIFY(looseOf().value(QStringLiteral("ready")).toObject().value(QStringLiteral("pushed")).toBool());
        // The PR is kept on the item: the card says it's opened.
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qlone"))->prUrl, QStringLiteral("https://github.com/o/r/pull/9"));
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qlone"))->prBranch, QStringLiteral("queue/qlone-x"));
        {
            const QJsonObject card = looseOf();
            QVERIFY(card.value(QStringLiteral("ready")).toObject().value(QStringLiteral("pr_current")).toBool());
            QCOMPARE(card.value(QStringLiteral("ready")).toObject().value(QStringLiteral("pr_number")).toInt(), 9);
        }

        // Dismiss: on the item, and the card is gone.
        QVERIFY(ipc("queue_stack_dismiss", QStringLiteral("qlone")).value(QStringLiteral("ok")).toBool());
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qlone"))->prDismissed, QStringLiteral("queue/qlone-x"));
        QVERIFY(looseOf().isEmpty());

        // Not dismissed but merged into main: gone too.
        it = *queue::loadItem(q.qdir, QStringLiteral("qlone"));
        it.prDismissed.clear();
        QVERIFY(queue::saveItem(q.qdir, it));
        QVERIFY(!looseOf().isEmpty());
        q.rig.git({QStringLiteral("merge"), QStringLiteral("-q"), QStringLiteral("--ff-only"), QStringLiteral("queue/qlone-x")});
        QVERIFY(looseOf().isEmpty());
        // Every git and gh above (the default branch included) ran off the
        // event loop.
        QCOMPARE(cortlandd::DaemonServer::queueGitOnMainThreadForTest(), m_queueGitOnMainBefore);
    }

    // queue_list asks git about every item and card at once: one for-each-ref
    // for which branches exist (locally and on origin), and no behind for
    // done items, however many pile up. Active items and Ready for PR cards
    // still say how far behind they are; queue_show still does for any item.
    void queueListBatchesGitAndSkipsDoneBehind() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        auto S = [](const char* s) { return QString::fromLatin1(s); };
        auto branchOn = [&](const QString& name, const QString& parent) {
            const QString tree = QString::fromUtf8(q.rig.git({S("rev-parse"), S("main^{tree}")})).trimmed();
            const QString c = QString::fromUtf8(q.rig.git({S("commit-tree"), tree, S("-p"), parent, S("-m"), name})).trimmed();
            q.rig.git({S("branch"), name, c});
        };
        auto item = [&](const QString& id, queue::State st, const QString& branch) {
            queue::Item it;
            it.id = id;
            it.title = S("item ") + id;
            it.state = st;
            it.branch = branch;
            it.base = S("main");
            return it;
        };
        // Every branch one commit off main; then main moves on by one, so
        // each is behind by 1.
        branchOn(S("queue/qactv-a"), S("main"));
        branchOn(S("queue/qlone-x"), S("main"));
        for (int i = 0; i < 6; ++i) branchOn(QStringLiteral("queue/qdon%1-d").arg(QChar(u'a' + i)), S("main"));
        {
            const QString tree = QString::fromUtf8(q.rig.git({S("rev-parse"), S("main^{tree}")})).trimmed();
            const QString c = QString::fromUtf8(q.rig.git({S("commit-tree"), tree, S("-p"), S("main"), S("-m"), S("on")})).trimmed();
            q.rig.git({S("update-ref"), S("refs/heads/main"), c});
        }
        // Origin has the loose card's branch.
        const QString origin = q.rig.dir.filePath(S("origin.git"));
        QProcess::execute(S("git"), {S("init"), S("-q"), S("--bare"), origin});
        q.rig.git({S("remote"), S("add"), S("origin"), origin});
        q.rig.git({S("push"), S("-q"), S("origin"), S("queue/qlone-x")});

        QVERIFY(queue::saveItem(q.qdir, item(S("qactv"), queue::State::Running, S("queue/qactv-a"))));
        queue::Item lone = item(S("qlone"), queue::State::Done, S("queue/qlone-x"));
        lone.verdict = S("accept");
        lone.acceptedBy = S("you");
        QVERIFY(queue::saveItem(q.qdir, lone));
        // Done items whose Ready for PR card was dismissed: nothing to show
        // but the items themselves.
        auto doneItem = [&](const QString& id, const QString& branch) {
            queue::Item it = item(id, queue::State::Done, branch);
            it.prDismissed = branch;
            return it;
        };
        QVERIFY(queue::saveItem(q.qdir, doneItem(S("qdona"), S("queue/qdona-d"))));

        auto list = [&]() {
            const QJsonObject r = q.rig.ipc({{S("action"), S("queue_list")}, {S("cwd"), q.root}});
            [&] { QVERIFY2(r.value(S("ok")).toBool(), qPrintable(r.value(S("error")).toString())); }();
            return r.value(S("result")).toObject();
        };
        auto itemOf = [](const QJsonObject& res, const QString& id) {
            for (const QJsonValue& v : res.value(QStringLiteral("items")).toArray())
                if (v.toObject().value(QStringLiteral("id")).toString() == id) return v.toObject();
            return QJsonObject();
        };
        auto cardOf = [](const QJsonObject& res, const QString& id) {
            for (const QJsonValue& v : res.value(QStringLiteral("stacks")).toArray())
                if (v.toObject().value(QStringLiteral("id")).toString() == id)
                    return v.toObject().value(QStringLiteral("ready")).toObject();
            return QJsonObject();
        };
        struct Runs {
            int revList, revParse, forEachRef;
        };
        auto runs = [] {
            using D = cortlandd::DaemonServer;
            return Runs{D::queueGitRunsForTest(QStringLiteral("rev-list")), D::queueGitRunsForTest(QStringLiteral("rev-parse")),
                        D::queueGitRunsForTest(QStringLiteral("for-each-ref"))};
        };

        // The git runs one queue_list makes. The queue window's own model
        // lists too, now and then, and its runs count as well: the fewest
        // over a few lists is the one list's own.
        auto measured = [&](QJsonObject* res) {
            Runs least{INT_MAX, INT_MAX, INT_MAX};
            for (int i = 0; i < 5; ++i) {
                const Runs before = runs();
                *res = list();
                const Runs after = runs();
                least.revList = std::min(least.revList, after.revList - before.revList);
                least.revParse = std::min(least.revParse, after.revParse - before.revParse);
                least.forEachRef = std::min(least.forEachRef, after.forEachRef - before.forEachRef);
            }
            return least;
        };

        // One done item.
        QJsonObject res;
        Runs one = measured(&res);
        // behind for the running item and the loose card only.
        QCOMPARE(one.revList, 2);
        QCOMPARE(one.forEachRef, 1);

        const QJsonObject active = itemOf(res, S("qactv"));
        QCOMPARE(active.value(S("behind")).toInt(), 1);
        QCOMPARE(active.value(S("behind_text")).toString(), S("behind main by 1"));
        for (const char* id : {"qlone", "qdona"}) {
            const QJsonObject done = itemOf(res, S(id));
            QVERIFY2(!done.isEmpty(), id);
            QVERIFY2(!done.contains(S("behind")) && !done.contains(S("behind_text")), id);
            QVERIFY2(!done.contains(S("diff")), id);  // finished runs skip per-item git in queue_list
        }
        QJsonObject card = cardOf(res, S("qlone"));
        QVERIFY(!card.isEmpty());
        QCOMPARE(card.value(S("exists")), QJsonValue(true));
        QCOMPARE(card.value(S("pushed")), QJsonValue(true));
        QCOMPARE(card.value(S("merged")), QJsonValue(false));
        QCOMPARE(card.value(S("behind")).toInt(), 1);
        QCOMPARE(card.value(S("behind_text")).toString(), S("behind main by 1"));

        // Five more done items: not one git run more.
        for (int i = 1; i < 6; ++i)
            QVERIFY(queue::saveItem(q.qdir, doneItem(QStringLiteral("qdon%1").arg(QChar(u'a' + i)),
                                                     QStringLiteral("queue/qdon%1-d").arg(QChar(u'a' + i)))));
        const Runs six = measured(&res);
        QCOMPARE(six.revList, 2);
        QCOMPARE(six.revParse, one.revParse);
        QCOMPARE(six.forEachRef, 1);
        for (int i = 0; i < 6; ++i) {
            const QJsonObject done = itemOf(res, QStringLiteral("qdon%1").arg(QChar(u'a' + i)));
            QVERIFY(!done.isEmpty());
            QVERIFY(!done.contains(S("behind")));
        }
        QCOMPARE(itemOf(res, S("qactv")).value(S("behind")).toInt(), 1);

        // Not on origin, and gone: the card's flags follow the refs.
        q.rig.git({S("push"), S("-q"), S("origin"), S(":queue/qlone-x")});
        card = cardOf(list(), S("qlone"));
        QCOMPARE(card.value(S("exists")), QJsonValue(true));
        QCOMPARE(card.value(S("pushed")), QJsonValue(false));
        // Merged into main: no card.
        q.rig.git({S("merge"), S("-q"), S("--no-edit"), S("queue/qlone-x")});
        QVERIFY(cardOf(list(), S("qlone")).isEmpty());

        // queue_show on a done item still says how far behind it is (main
        // has the merge now too).
        const int behindNow =
            QString::fromUtf8(q.rig.git({S("rev-list"), S("--count"), S("queue/qdona-d..main")})).trimmed().toInt();
        QCOMPARE(behindNow, 3);
        const QJsonObject shown = q.rig.ipc({{S("action"), S("queue_show")}, {S("id"), S("qdona")}, {S("cwd"), q.root}})
                                      .value(S("result")).toObject().value(S("item")).toObject();
        QCOMPARE(shown.value(S("behind")).toInt(), behindNow);
        QCOMPARE(shown.value(S("behind_text")).toString(), S("behind main by 3"));
    }

    // [queue] retain_days: watching a repository's queue prunes finished
    // runs older than that (item files, reports, evidence; a stack only
    // whole), never a git branch; 0 keeps everything. queue_list asks git
    // nothing about a finished run's items.
    void queueRetentionPrunesFinishedRuns() {
        for (const bool off : {false, true}) {
            QueueTabRig q;
            wire(q.rig);
            QVERIFY(q.ready(off ? "retain_days = 0\n" : ""));
            const QString old = QDateTime::currentDateTimeUtc().addDays(-120).toString(Qt::ISODate);
            const QString recent = QDateTime::currentDateTimeUtc().addDays(-3).toString(Qt::ISODate);
            const QString tree = QString::fromUtf8(q.rig.git({QStringLiteral("rev-parse"), QStringLiteral("main^{tree}")})).trimmed();
            auto branch = [&](const QString& name) {
                const QString c = QString::fromUtf8(q.rig.git({QStringLiteral("commit-tree"), tree, QStringLiteral("-p"),
                                                               QStringLiteral("main"), QStringLiteral("-m"), name})).trimmed();
                q.rig.git({QStringLiteral("branch"), name, c});
            };
            auto hasBranch = [&](const QString& name) {
                return !q.rig.git({QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("-q"),
                                   QStringLiteral("refs/heads/") + name}).trimmed().isEmpty();
            };
            auto item = [&](const QString& id, queue::State st, const QString& finished, const QString& stack = {}) {
                queue::Item it;
                it.id = id;
                it.title = QStringLiteral("item ") + id;
                it.state = st;
                it.stack = stack;
                it.finished = finished;
                it.base = QStringLiteral("main");
                if (st == queue::State::Done) {
                    it.branch = QStringLiteral("queue/") + id + QStringLiteral("-x");
                    branch(it.branch);
                }
                QVERIFY(queue::saveItem(q.qdir, it));
            };
            auto stack = [&](const QString& id, const QStringList& items) {
                queue::Stack st;
                st.id = id;
                st.title = QStringLiteral("stack ") + id;
                st.items = items;
                QVERIFY(queue::createStack(q.qdir, st));
            };
            q.rig.write(QStringLiteral("repo/.cortland/queue/reports/qad22.md"), "report\n");
            q.rig.write(QStringLiteral("repo/.cortland/queue/reports/qad22/shot.png"), "png");
            item(QStringLiteral("qad22"), queue::State::Done, old);
            item(QStringLiteral("qnew2"), queue::State::Done, recent);
            stack(QStringLiteral("sad22"), {QStringLiteral("qsa22"), QStringLiteral("qsa23")});
            item(QStringLiteral("qsa22"), queue::State::Done, old, QStringLiteral("sad22"));
            item(QStringLiteral("qsa23"), queue::State::Dropped, old, QStringLiteral("sad22"));
            stack(QStringLiteral("smx22"), {QStringLiteral("qsb22"), QStringLiteral("qsb23")});
            item(QStringLiteral("qsb22"), queue::State::Done, old, QStringLiteral("smx22"));
            item(QStringLiteral("qsb23"), queue::State::Done, recent, QStringLiteral("smx22"));
            q.add(QStringLiteral("qpen2"));

            // Any queue request watches the queue, which prunes.
            const QJsonObject list = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")},
                                                {QStringLiteral("cwd"), q.root}});
            QVERIFY(list.value(QStringLiteral("ok")).toBool());
            const QString old1 = queue::itemPath(q.qdir, QStringLiteral("qad22"));
            if (off) {
                QTest::qWait(1000);
                QVERIFY(QFileInfo::exists(old1));
                QVERIFY(QFileInfo::exists(queue::stackPath(q.qdir, QStringLiteral("sad22"))));
                QVERIFY(QFileInfo::exists(queue::evidenceDir(q.qdir, QStringLiteral("qad22"))));
            } else {
                QVERIFY(QTest::qWaitFor([&] { return !QFileInfo::exists(old1); }, 10000));
                QVERIFY(QTest::qWaitFor([&] { return !QFileInfo::exists(queue::stackPath(q.qdir, QStringLiteral("sad22"))); }, 10000));
                QVERIFY(!QFileInfo::exists(queue::reportPath(q.qdir, QStringLiteral("qad22"))));
                QVERIFY(!QFileInfo::exists(queue::evidenceDir(q.qdir, QStringLiteral("qad22"))));
                QVERIFY(!QFileInfo::exists(queue::itemPath(q.qdir, QStringLiteral("qsa22"))));
                QVERIFY(!QFileInfo::exists(queue::itemPath(q.qdir, QStringLiteral("qsa23"))));
            }
            // What stays either way: too recent, a stack with a recent phase (whole), open work.
            for (const char* id : {"qnew2", "qsb22", "qsb23", "qpen2"})
                QVERIFY2(QFileInfo::exists(queue::itemPath(q.qdir, QString::fromLatin1(id))), id);
            QVERIFY(QFileInfo::exists(queue::stackPath(q.qdir, QStringLiteral("smx22"))));
            // Branches are never touched.
            for (const char* b : {"queue/qad22-x", "queue/qsa22-x", "queue/qnew2-x", "queue/qsb22-x", "queue/qsb23-x"})
                QVERIFY2(hasBranch(QString::fromLatin1(b)), b);

            // A finished run's items come without git's fields; queue_show still has them.
            const QJsonObject res = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")},
                                               {QStringLiteral("cwd"), q.root}}).value(QStringLiteral("result")).toObject();
            bool seen = false;
            for (const QJsonValue& v : res.value(QStringLiteral("items")).toArray()) {
                const QJsonObject o = v.toObject();
                if (o.value(QStringLiteral("id")).toString() != QLatin1String("qnew2")) continue;
                seen = true;
                QVERIFY(!o.contains(QStringLiteral("diff")));
                QVERIFY(!o.contains(QStringLiteral("behind")));
            }
            QVERIFY(seen);
            const QJsonObject shown = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_show")},
                                                 {QStringLiteral("id"), QStringLiteral("qnew2")},
                                                 {QStringLiteral("cwd"), q.root}})
                                          .value(QStringLiteral("result")).toObject().value(QStringLiteral("item")).toObject();
            QVERIFY(shown.contains(QStringLiteral("behind")));
        }
    }

    void queueStackReadyOnLastAccept() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        QList<QJsonObject> ready;
        QObject::connect(&q.win, &DaemonControlClient::stateEvent, &q.window->context, [&](const QJsonObject& e) {
            if (e.value(QStringLiteral("needs")).toObject().value(QStringLiteral("kind")).toString() == QLatin1String("stack_ready"))
                ready << e.value(QStringLiteral("needs")).toObject();
        });
        auto ipc = [&](const char* action, const QString& id) {
            return q.rig.ipc({{QStringLiteral("action"), QString::fromLatin1(action)}, {QStringLiteral("id"), id},
                              {QStringLiteral("cwd"), q.root}});
        };
        auto readyOf = [&]() {
            const QJsonObject res = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")}, {QStringLiteral("cwd"), q.root}})
                                        .value(QStringLiteral("result")).toObject();
            for (const QJsonValue& v : res.value(QStringLiteral("stacks")).toArray())
                if (v.toObject().value(QStringLiteral("id")).toString() == QLatin1String("sstkq"))
                    return v.toObject().value(QStringLiteral("ready")).toObject();
            return QJsonObject();
        };
        // Phase 1 accepted by the agent; phase 2, on its branch, in review.
        // Each branch a commit on the one before (not merged into main).
        auto branchOn = [&](const QString& name, const QString& parent) {
            const QString tree = QString::fromUtf8(q.rig.git({QStringLiteral("rev-parse"), QStringLiteral("main^{tree}")})).trimmed();
            const QString c = QString::fromUtf8(q.rig.git({QStringLiteral("commit-tree"), tree, QStringLiteral("-p"), parent,
                                                           QStringLiteral("-m"), name})).trimmed();
            q.rig.git({QStringLiteral("branch"), name, c});
        };
        branchOn(QStringLiteral("queue/qsraa-a"), QStringLiteral("main"));
        branchOn(QStringLiteral("queue/qsrab-b"), QStringLiteral("queue/qsraa-a"));
        queue::Stack st;
        st.id = QStringLiteral("sstkq");
        st.title = QStringLiteral("Parser");
        st.items = {QStringLiteral("qsraa"), QStringLiteral("qsrab")};
        QVERIFY(queue::createStack(q.qdir, st));
        auto phase = [&](const QString& id, queue::State s, const QString& branch, const QString& base) {
            queue::Item it;
            it.id = id;
            it.title = QStringLiteral("Phase ") + id;
            it.state = s;
            it.stack = st.id;
            it.branch = branch;
            it.base = base;
            return it;
        };
        queue::Item p1 = phase(QStringLiteral("qsraa"), queue::State::Done, QStringLiteral("queue/qsraa-a"), QStringLiteral("main"));
        p1.verdict = QStringLiteral("accept");
        p1.verdictText = QStringLiteral("Tokens covered.");
        p1.acceptedBy = QStringLiteral("agent");
        QVERIFY(queue::saveItem(q.qdir, p1));
        QVERIFY(queue::saveItem(q.qdir, phase(QStringLiteral("qsrab"), queue::State::Review, QStringLiteral("queue/qsrab-b"),
                                              QStringLiteral("queue/qsraa-a"))));
        QVERIFY(readyOf().isEmpty());
        QVERIFY(!ipc("queue_stack_dismiss", st.id).value(QStringLiteral("ok")).toBool());

        // The phone's view: the public events stream, filtered to the queue.
        EventsFollower phone;
        QVERIFY(phone.follow(q.rig.ctrl, {{QStringLiteral("action"), QStringLiteral("events")},
                                          {QStringLiteral("type"), QStringLiteral("queue")}}));
        QTRY_VERIFY_WITH_TIMEOUT((ipc("queue_stop", QString()), !phone.lines().isEmpty()), 5000);
        QVERIFY(ipc("queue_accept", QStringLiteral("qsrab")).value(QStringLiteral("ok")).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 1, 5000);
        auto publicReady = [&] {
            for (const QJsonObject& e : phone.lines())
                if (e.value(QStringLiteral("needs")).toObject().value(QStringLiteral("kind")).toString() ==
                    QLatin1String("stack_ready"))
                    return e;
            return QJsonObject();
        };
        QTRY_VERIFY_WITH_TIMEOUT(!publicReady().isEmpty(), 5000);
        {
            const QJsonObject e = publicReady();
            QCOMPARE(e.value(QStringLiteral("type")).toString(), QStringLiteral("queue"));
            QCOMPARE(e.value(QStringLiteral("root")).toString(), q.root);
            QCOMPARE(e.value(QStringLiteral("repo")).toString(), QFileInfo(q.root).fileName());
            QVERIFY(!e.value(QStringLiteral("at")).toString().isEmpty());
            QVERIFY(!e.contains(QStringLiteral("renamed")));
            // The same needs object the window hears.
            QCOMPARE(e.value(QStringLiteral("needs")).toObject(), ready[0]);
        }
        for (const QJsonObject& e : phone.lines())
            QCOMPARE(e.value(QStringLiteral("type")).toString(), QStringLiteral("queue"));
        QCOMPARE(ready[0].value(QStringLiteral("stack")).toString(), st.id);
        QCOMPARE(ready[0].value(QStringLiteral("title")).toString(), QStringLiteral("Parser"));
        QCOMPARE(ready[0].value(QStringLiteral("branch")).toString(), QStringLiteral("queue/qsrab-b"));
        QCOMPARE(ready[0].value(QStringLiteral("base")).toString(), QStringLiteral("main"));
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qsrab"))->acceptedBy, QStringLiteral("you"));

        QJsonObject r = readyOf();
        QCOMPARE(r.value(QStringLiteral("branch")).toString(), QStringLiteral("queue/qsrab-b"));
        QVERIFY(r.value(QStringLiteral("exists")).toBool());
        QVERIFY(!r.value(QStringLiteral("merged")).toBool());
        QVERIFY(!r.value(QStringLiteral("dismissed")).toBool());
        QCOMPARE(r.value(QStringLiteral("pushed")), QJsonValue(false));  // no origin at all yet
        QCOMPARE(r.value(QStringLiteral("behind")).toInt(), 0);
        QJsonArray phases = r.value(QStringLiteral("phases")).toArray();
        QCOMPARE(phases.size(), 2);
        QCOMPARE(phases[0].toObject().value(QStringLiteral("accepted_by")).toString(), QStringLiteral("agent"));
        QCOMPARE(phases[0].toObject().value(QStringLiteral("verdict_text")).toString(), QStringLiteral("Tokens covered."));
        QCOMPARE(phases[1].toObject().value(QStringLiteral("accepted_by")).toString(), QStringLiteral("you"));
        QCOMPARE(phases[1].toObject().value(QStringLiteral("evidence")).toInt(), 0);

        // Open diff: a checkout of the branch, against the stack's base.
        const QJsonObject diff = ipc("queue_stack_diff", st.id);
        QVERIFY2(diff.value(QStringLiteral("ok")).toBool(), qPrintable(diff.value(QStringLiteral("error")).toString()));
        const QString wt = diff.value(QStringLiteral("result")).toObject().value(QStringLiteral("worktree")).toString();
        QCOMPARE(diff.value(QStringLiteral("result")).toObject().value(QStringLiteral("base")).toString(), QStringLiteral("main"));
        QVERIFY(QFileInfo(wt).isDir());
        {
            QProcess g;
            g.setWorkingDirectory(wt);
            g.start(QStringLiteral("git"), {QStringLiteral("branch"), QStringLiteral("--show-current")});
            QVERIFY(g.waitForFinished(5000));
            QCOMPARE(QString::fromUtf8(g.readAllStandardOutput()).trimmed(), QStringLiteral("queue/qsrab-b"));
        }

        // Open PR: pushes the branch, then creates its PR with a fake gh (or
        // finds the open one); never merges.
        const QString bin = q.rig.dir.filePath(QStringLiteral("bin"));
        q.rig.write(QStringLiteral("bin/gh"),
                    "#!/bin/sh\nd=$(dirname \"$0\")\necho \"$*\" >> \"$d/gh.log\"\n"
                    "case \"$1 $2\" in\n"
                    "  'pr view') if [ -e \"$d/pr-open\" ]; then echo '{\"url\":\"https://github.com/o/r/pull/7\",\"state\":\"OPEN\"}'; "
                    "exit 0; fi; echo 'no pull requests found' >&2; exit 1;;\n"
                    "  'pr create') echo 'https://github.com/o/r/pull/8';;\n"
                    "  *) exit 1;;\nesac\n");
        QFile(bin + QStringLiteral("/gh")).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        const QByteArray oldPath = qgetenv("PATH");
        qputenv("PATH", bin.toUtf8() + ":" + oldPath);
        auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
        QVERIFY(q.status().value(QStringLiteral("gh")).toBool());
        // No origin to push to: git's reason, and no PR.
        QJsonObject pr = ipc("queue_stack_pr", st.id);
        QVERIFY(!pr.value(QStringLiteral("ok")).toBool());
        QVERIFY2(pr.value(QStringLiteral("error")).toString().startsWith(QStringLiteral("Couldn't push queue/qsrab-b: ")),
                 qPrintable(pr.value(QStringLiteral("error")).toString()));
        QVERIFY(!q.rig.read(QStringLiteral("bin/gh.log")).contains("create"));
        const QString origin = q.rig.dir.filePath(QStringLiteral("origin.git"));
        QProcess::execute(QStringLiteral("git"), {QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("--bare"), origin});
        q.rig.git({QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"), origin});
        QCOMPARE(readyOf().value(QStringLiteral("pushed")), QJsonValue(false));
        pr = ipc("queue_stack_pr", st.id);
        QVERIFY2(pr.value(QStringLiteral("ok")).toBool(), qPrintable(pr.value(QStringLiteral("error")).toString()));
        QCOMPARE(pr.value(QStringLiteral("result")).toObject().value(QStringLiteral("url")).toString(),
                 QStringLiteral("https://github.com/o/r/pull/8"));
        QVERIFY(!pr.value(QStringLiteral("result")).toObject().value(QStringLiteral("existing")).toBool());
        QCOMPARE(readyOf().value(QStringLiteral("pushed")), QJsonValue(true));  // on origin now
        // Kept on the stack, with the branch it pushed.
        QCOMPARE(queue::loadStack(q.qdir, st.id)->prUrl, QStringLiteral("https://github.com/o/r/pull/8"));
        QCOMPARE(queue::loadStack(q.qdir, st.id)->prBranch, QStringLiteral("queue/qsrab-b"));
        QVERIFY(readyOf().value(QStringLiteral("pr_current")).toBool());
        QCOMPARE(readyOf().value(QStringLiteral("pr_number")).toInt(), 8);
        {
            const QByteArray log = q.rig.read(QStringLiteral("bin/gh.log"));
            QVERIFY2(log.contains("pr create --base main --head queue/qsrab-b --title Parser --body "), log.constData());
            QVERIFY2(log.contains("## Phases"), log.constData());
        }
        q.rig.write(QStringLiteral("bin/pr-open"), "");
        pr = ipc("queue_stack_pr", st.id).value(QStringLiteral("result")).toObject();
        QCOMPARE(pr.value(QStringLiteral("url")).toString(), QStringLiteral("https://github.com/o/r/pull/7"));
        QVERIFY(pr.value(QStringLiteral("existing")).toBool());
        const QByteArray log = q.rig.read(QStringLiteral("bin/gh.log"));
        QCOMPARE(log.count("pr create"), 1);
        QVERIFY2(!log.contains("merge"), log.constData());

        // Dismiss: in the stack file, and no event.
        QVERIFY(ipc("queue_stack_dismiss", st.id).value(QStringLiteral("ok")).toBool());
        QCOMPARE(queue::loadStack(q.qdir, st.id)->dismissed, QStringLiteral("queue/qsrab-b"));
        QVERIFY(readyOf().value(QStringLiteral("dismissed")).toBool());

        // A fix in line (in review here) means the stack isn't finished: no
        // card meanwhile. Accepted, it moves the branch: the card and the
        // event come back.
        branchOn(QStringLiteral("queue/qsrfx-f"), QStringLiteral("queue/qsrab-b"));
        queue::Item fix = phase(QStringLiteral("qsrfx"), queue::State::Review, QStringLiteral("queue/qsrfx-f"),
                                QStringLiteral("queue/qsrab-b"));
        fix.fixOf = QStringLiteral("qsrab");
        QVERIFY(queue::saveItem(q.qdir, fix));
        st = *queue::loadStack(q.qdir, st.id);
        st.items << fix.id;
        QVERIFY(queue::saveStack(q.qdir, st));
        QVERIFY(readyOf().isEmpty());
        QCOMPARE(ready.size(), 1);
        QVERIFY(ipc("queue_accept", fix.id).value(QStringLiteral("ok")).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(ready.size(), 2, 5000);
        QCOMPARE(ready[1].value(QStringLiteral("branch")).toString(), QStringLiteral("queue/qsrfx-f"));
        r = readyOf();
        QVERIFY(!r.value(QStringLiteral("dismissed")).toBool());
        // Its PR (pull/7, found open last) no longer has the branch.
        QCOMPARE(r.value(QStringLiteral("pr_url")).toString(), QStringLiteral("https://github.com/o/r/pull/7"));
        QVERIFY(!r.value(QStringLiteral("pr_current")).toBool());
        QCOMPARE(r.value(QStringLiteral("open_fixes")).toInt(), 0);
        QCOMPARE(r.value(QStringLiteral("fixes")).toArray().first().toObject().value(QStringLiteral("state")).toString(),
                 QStringLiteral("done"));
        QVERIFY(ipc("queue_stack_dismiss", st.id).value(QStringLiteral("ok")).toBool());

        // Other queue changes raise nothing more.
        q.add(QStringLiteral("qsrzz"));
        QVERIFY(ipc("queue_drop", QStringLiteral("qsrzz")).value(QStringLiteral("ok")).toBool());
        QTest::qWait(300);
        QCOMPARE(ready.size(), 2);
        // Dismiss, Open diff, Open PR and both stack_ready events found the
        // default branch off the event loop: no git or gh ran on it.
        QCOMPARE(cortlandd::DaemonServer::queueGitOnMainThreadForTest(), m_queueGitOnMainBefore);

        // Dismissed stays dismissed after a restart.
        DaemonPty::killAllSessions(q.rig.sock);
        q.win.detach();
        q.rig.daemon.reset();
        QVERIFY(q.rig.listen());
        QVERIFY(readyOf().value(QStringLiteral("dismissed")).toBool());
    }

    // Queue changes reach the public events stream (protocol §4.3) as
    // {type:"queue", root, repo, at}, live only: never in a backlog, and a
    // type filter keeps them from other followers.
    void queueChangesReachTheEventsStream() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        auto stop = [&] {
            return q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_stop")}, {QStringLiteral("cwd"), q.root}});
        };
        QVERIFY(stop().value(QStringLiteral("ok")).toBool());  // the queue exists before anyone follows

        EventsFollower all, queued, agents;
        QVERIFY(all.follow(q.rig.ctrl, {{QStringLiteral("action"), QStringLiteral("events")},
                                        {QStringLiteral("backlog"), true}}));
        QVERIFY(queued.follow(q.rig.ctrl, {{QStringLiteral("action"), QStringLiteral("events")},
                                           {QStringLiteral("type"), QStringLiteral("queue")},
                                           {QStringLiteral("backlog"), true}}));
        QVERIFY(agents.follow(q.rig.ctrl, {{QStringLiteral("action"), QStringLiteral("events")},
                                           {QStringLiteral("type"), QStringLiteral("agent_state")}}));
        // Nothing queued in a backlog.
        QTest::qWait(300);
        QVERIFY(queued.lines().isEmpty());
        QVERIFY(all.ofType(QStringLiteral("queue")).isEmpty());

        int stops = 0;
        QTRY_VERIFY_WITH_TIMEOUT((++stops, stop(), !queued.lines().isEmpty() &&
                                                       !all.ofType(QStringLiteral("queue")).isEmpty()),
                                 5000);
        QVERIFY(queued.lines().size() <= stops);
        for (const QJsonObject& e : queued.lines()) {
            QCOMPARE(e.value(QStringLiteral("type")).toString(), QStringLiteral("queue"));
            QCOMPARE(e.value(QStringLiteral("root")).toString(), q.root);
            QCOMPARE(e.value(QStringLiteral("repo")).toString(), QFileInfo(q.root).fileName());
            QVERIFY(QDateTime::fromString(e.value(QStringLiteral("at")).toString(), Qt::ISODate).isValid());
            QVERIFY(!e.contains(QStringLiteral("needs")));  // only when something needs you
            QVERIFY(!e.contains(QStringLiteral("renamed")));
            QVERIFY(!e.contains(QStringLiteral("kind")));
        }
        QTest::qWait(200);
        QVERIFY(agents.ofType(QStringLiteral("queue")).isEmpty());
    }

    // review: send_back sends the feedback itself, the worker's next report
    // gets a fresh review, and after max_review_rounds it's yours.
    void queueReviewerSendsBackUpToMaxRounds() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready("review = \"send_back\"\nmax_review_rounds = 1\n"));
        r.verdict("send_back", "Add the empty case.");
        r.add(QStringLiteral("qrev2"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        // Round 1: sent back by itself, to the worker, as the reviewer's feedback.
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("verdict.out")).contains("sent_back"), 30000);
        QCOMPARE(r.item(QStringLiteral("qrev2"))->state, queue::State::Running);
        QVERIFY(r.item(QStringLiteral("qrev2"))->verdict.isEmpty());
        QCOMPARE(r.item(QStringLiteral("qrev2"))->reviewRound, 1);
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(QStringLiteral("qrev2")).contains(QStringLiteral("feedback")), 5000);
        QVERIFY(r.taskFile(QStringLiteral("qrev2")).contains(QStringLiteral("Add the empty case.")));

        // The worker reports again: checks, then review 2, whose send back is yours.
        r.q.rig.write(QStringLiteral("again-qrev2"), "");
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qrev2"))->verdict == QLatin1String("send_back"), 30000);
        const queue::Item it = *r.item(QStringLiteral("qrev2"));
        QCOMPARE(it.state, queue::State::Review);
        QCOMPARE(it.reviewRound, 2);
        QCOMPARE(r.reviewerSplits().size(), 2);
        const QJsonArray reviews = r.show(QStringLiteral("qrev2")).value(QStringLiteral("reviews")).toArray();
        QCOMPARE(reviews.size(), 2);
        QCOMPARE(reviews.at(0).toObject().value(QStringLiteral("action")).toString(), QStringLiteral("sent_back"));
        QCOMPARE(reviews.at(1).toObject().value(QStringLiteral("action")).toString(), QStringLiteral("for_you"));
        QVERIFY(reviews.at(1).toObject().value(QStringLiteral("why")).toString().contains(QStringLiteral("once")));
    }

    // review: accept accepts on its own (never merging), and with followups
    // = ready the fix items the reviewer added are marked ready.
    void queueReviewerAcceptsWithReadyFollowups() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready("review = \"accept\"\nfollowups = \"ready\"\n"));
        r.q.rig.useChecks();  // so a fix item may be ready
        r.verdict("follow_ups", "Accepted: the parser works. Added a fix for the empty case.");
        r.add(QStringLiteral("qrev3"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qrev3"))->state == queue::State::Done, 30000);
        const queue::Item it = *r.item(QStringLiteral("qrev3"));
        QCOMPARE(it.verdict, QStringLiteral("follow_ups"));
        QCOMPARE(it.verdictText, QStringLiteral("Accepted: the parser works. Added a fix for the empty case."));
        QCOMPARE(it.followups.size(), 1);
        QCOMPARE(it.fixes, it.followups);
        const auto fix = r.item(it.followups.first());
        QVERIFY(fix);
        QVERIFY2(fix->state != queue::State::Draft, qPrintable(queue::stateName(fix->state)));
        // Never merged: main is where it was.
        QCOMPARE(r.q.rig.git({QStringLiteral("rev-list"), QStringLiteral("--count"), QStringLiteral("main")}).trimmed(),
                 QByteArray("1"));
        const QJsonArray reviews = r.show(QStringLiteral("qrev3")).value(QStringLiteral("reviews")).toArray();
        QCOMPARE(reviews.first().toObject().value(QStringLiteral("action")).toString(), QStringLiteral("accepted"));
        QCOMPARE(reviews.first().toObject().value(QStringLiteral("readied")).toArray().first().toString(), fix->id);
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(QStringLiteral("qrev3")).contains(QStringLiteral("(marked ready)")), 5000);
    }

    // follow_ups without a fix item added first is refused; the reviewer
    // can then add one and give it.
    void queueReviewerFollowupsNeedFixItems() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        // A reviewer that gives follow_ups before adding anything.
        r.q.rig.write(QStringLiteral("reviewer.sh"),
                      "d=$(dirname \"$0\")\nbrief=${!#}\n"
                      "id=$(grep -o 'Review queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                      "\"$CTL\" queue verdict \"$id\" follow_ups 'Some left.' >>\"$d/first.out\" 2>&1\n"
                      "\"$CTL\" queue add --fix-of \"$id\" 'Left over.' >/dev/null 2>&1\n"
                      "\"$CTL\" queue verdict \"$id\" follow-ups 'Accepted; added a fix.' >>\"$d/verdict.out\" 2>&1\n"
                      "sleep 60\n");
        r.add(QStringLiteral("qrev4"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qrev4"))->verdict == QLatin1String("follow_ups"), 30000);
        QVERIFY2(r.q.rig.read(QStringLiteral("first.out")).contains("add each follow-up first"),
                 r.q.rig.read(QStringLiteral("first.out")).constData());
        const queue::Item it = *r.item(QStringLiteral("qrev4"));
        QCOMPARE(it.state, queue::State::Review);  // suggest: accepting is yours
        QCOMPARE(it.followups.size(), 1);
        QCOMPARE(r.item(it.followups.first())->state, queue::State::Draft);  // followups = draft
    }

    // While the agent reviews, the item isn't yours yet: accept and send
    // back are refused (they'd race its verdict). Decide without the
    // reviewer stops it first (its pane closes, the task file says so), and
    // then accepting works; the item is done without a verdict.
    void queueAcceptStopsTheReview() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");  // never decides
        r.add(QStringLiteral("qrev5"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1 && !r.item(QStringLiteral("qrev5"))->reviewer.isEmpty(), 30000);
        QVERIFY(queue::reviewing(*r.item(QStringLiteral("qrev5"))));
        QCOMPARE(r.show(QStringLiteral("qrev5")).value(QStringLiteral("agent_review")).toString(), QStringLiteral("reviewing"));
        auto act = [&](const QString& action, const QString& text = {}) {
            QJsonObject req{{QStringLiteral("action"), action}, {QStringLiteral("id"), QStringLiteral("qrev5")},
                            {QStringLiteral("cwd"), r.q.root}};
            if (!text.isEmpty()) req[QStringLiteral("text")] = text;
            return r.q.rig.ipc(req);
        };
        const QJsonObject early = act(QStringLiteral("queue_accept"));
        QVERIFY(!early.value(QStringLiteral("ok")).toBool());
        QVERIFY2(early.value(QStringLiteral("error")).toString().contains(QStringLiteral("still reviewing")),
                 qPrintable(early.value(QStringLiteral("error")).toString()));
        const QJsonObject earlyBack = act(QStringLiteral("queue_send_back"), QStringLiteral("Add the empty case."));
        QVERIFY(!earlyBack.value(QStringLiteral("ok")).toBool());
        QVERIFY2(earlyBack.value(QStringLiteral("error")).toString().contains(QStringLiteral("still reviewing")),
                 qPrintable(earlyBack.value(QStringLiteral("error")).toString()));
        QVERIFY(queue::reviewing(*r.item(QStringLiteral("qrev5"))));  // untouched
        QVERIFY(!r.item(QStringLiteral("qrev5"))->reviewModel.isEmpty());  // named on its sign-off
        QCOMPARE(r.item(QStringLiteral("qrev5"))->state, queue::State::Review);
        const QString model = r.item(QStringLiteral("qrev5"))->reviewModel;
        const QString reviewerPane = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                                  {QStringLiteral("task"), r.item(QStringLiteral("qrev5"))->task}})
                                         .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers"))
                                         .toArray().at(1).toObject().value(QStringLiteral("pane_id")).toString();
        QVERIFY(!reviewerPane.isEmpty());
        auto closed = [&] {
            for (const QJsonObject& c : r.q.window->requests(QStringLiteral("pane_close")))
                if (c.value(QStringLiteral("pane_id")).toString() == reviewerPane) return true;
            return false;
        };
        QVERIFY(!closed());
        // The escape.
        const QJsonObject decided = act(QStringLiteral("queue_decide"));
        QVERIFY2(decided.value(QStringLiteral("ok")).toBool(), qPrintable(decided.value(QStringLiteral("error")).toString()));
        // It closes the reviewer's pane itself, before anything else you do.
        QTRY_VERIFY_WITH_TIMEOUT(closed(), 5000);
        {
            const queue::Item stopped = *r.item(QStringLiteral("qrev5"));
            QVERIFY(!queue::reviewing(stopped));
            QCOMPARE(stopped.state, queue::State::Review);
            // The stopped review's fields go: no reviewer or model left on it.
            QVERIFY(stopped.reviewer.isEmpty() && stopped.reviewModel.isEmpty() && stopped.reviewStarted.isEmpty());
        }
        const QJsonObject shown = r.show(QStringLiteral("qrev5"));
        QVERIFY(!shown.contains(QStringLiteral("agent_review")));
        // Its history says why there's no verdict, and whose review it was.
        const QJsonArray reviews = shown.value(QStringLiteral("reviews")).toArray();
        QCOMPARE(reviews.size(), 1);
        QCOMPARE(reviews.first().toObject().value(QStringLiteral("action")).toString(), QStringLiteral("stopped"));
        QCOMPARE(reviews.first().toObject().value(QStringLiteral("by")).toString(), QStringLiteral("you"));
        QCOMPARE(reviews.first().toObject().value(QStringLiteral("round")).toInt(), 1);
        QCOMPARE(reviews.first().toObject().value(QStringLiteral("review_model")).toString(), model);
        QVERIFY(!act(QStringLiteral("queue_decide")).value(QStringLiteral("ok")).toBool());  // not under review any more
        const QJsonObject accepted = act(QStringLiteral("queue_accept"));
        QVERIFY2(accepted.value(QStringLiteral("ok")).toBool(), qPrintable(accepted.value(QStringLiteral("error")).toString()));
        const queue::Item it = *r.item(QStringLiteral("qrev5"));
        QCOMPARE(it.state, queue::State::Done);
        QVERIFY(it.verdict.isEmpty() && it.reviewStarted.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(QStringLiteral("qrev5")).contains(QStringLiteral("Review stopped: you decide without the reviewer.")), 5000);
    }

    // After Decide without the reviewer, Send back is yours: the feedback
    // goes to the worker, the item runs again.
    void queueDecideThenSendBack() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");  // never decides
        r.add(QStringLiteral("qdsbk"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1 && !r.item(QStringLiteral("qdsbk"))->reviewer.isEmpty(), 30000);
        auto act = [&](const QString& action, const QString& text = {}) {
            QJsonObject req{{QStringLiteral("action"), action}, {QStringLiteral("id"), QStringLiteral("qdsbk")},
                            {QStringLiteral("cwd"), r.q.root}};
            if (!text.isEmpty()) req[QStringLiteral("text")] = text;
            return r.q.rig.ipc(req);
        };
        QVERIFY(act(QStringLiteral("queue_decide")).value(QStringLiteral("ok")).toBool());
        const QJsonObject back = act(QStringLiteral("queue_send_back"), QStringLiteral("Add the empty case."));
        QVERIFY2(back.value(QStringLiteral("ok")).toBool(), qPrintable(back.value(QStringLiteral("error")).toString()));
        const queue::Item it = *r.item(QStringLiteral("qdsbk"));
        QCOMPARE(it.state, queue::State::Running);
        QVERIFY(it.verdict.isEmpty() && it.reviewStarted.isEmpty() && it.reviewPending.isEmpty());
    }

    // queue_decide is the person's: not from an agent's pane (here the
    // reviewer's own, a task's worker).
    void queueDecideRefusedFromAnAgentPane() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"),
                      "d=$(dirname \"$0\")\nbrief=${!#}\n"
                      "id=$(grep -o 'Review queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                      "\"$CTL\" queue decide \"$id\" >\"$d/decide.out\" 2>&1\n"
                      "sleep 60\n");
        r.add(QStringLiteral("qdagk"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!r.q.rig.read(QStringLiteral("decide.out")).isEmpty(), 30000);
        QVERIFY2(r.q.rig.read(QStringLiteral("decide.out")).contains("Not from an agent's pane"),
                 r.q.rig.read(QStringLiteral("decide.out")).constData());
        QVERIFY(queue::reviewing(*r.item(QStringLiteral("qdagk"))));  // its review goes on
    }

    // A verdict that comes after you decided doesn't land: not one given
    // after queue_decide, nor one whose worktree snapshot was still running
    // when you decided.
    void queueLateVerdictAfterDecide() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        // Gives its verdict once the test says so, marking that it has.
        r.q.rig.write(QStringLiteral("reviewer.sh"),
                      "d=$(dirname \"$0\")\nbrief=${!#}\n"
                      "id=$(grep -o 'Review queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                      "while [ ! -e \"$d/go-$id\" ]; do sleep 0.1; done\n"
                      "touch \"$d/giving-$id\"\n"
                      "\"$CTL\" queue verdict \"$id\" accept 'Fine.' >\"$d/verdict-$id.out\" 2>&1\n"
                      "sleep 60\n");
        auto act = [&](const QString& id, const QString& action) {
            return r.q.rig.ipc({{QStringLiteral("action"), action}, {QStringLiteral("id"), id}, {QStringLiteral("cwd"), r.q.root}});
        };
        // After queue_decide.
        r.add(QStringLiteral("qlate"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(QStringLiteral("qlate"))->reviewer.isEmpty(), 30000);
        QVERIFY(act(QStringLiteral("qlate"), QStringLiteral("queue_decide")).value(QStringLiteral("ok")).toBool());
        r.q.rig.write(QStringLiteral("go-qlate"), "");
        QTRY_VERIFY_WITH_TIMEOUT(!r.q.rig.read(QStringLiteral("verdict-qlate.out")).isEmpty(), 15000);
        QVERIFY2(r.q.rig.read(QStringLiteral("verdict-qlate.out")).contains("isn't waiting for a review"),
                 r.q.rig.read(QStringLiteral("verdict-qlate.out")).constData());
        QVERIFY(r.item(QStringLiteral("qlate"))->verdict.isEmpty());

        // Mid-snapshot: its verdict is in, its worktree being checked, when you decide.
        QMetaObject::invokeMethod(r.q.rig.daemon->server, [&] { r.q.rig.daemon->server->setQueueSnapDelayForTest(2500); },
                                  Qt::BlockingQueuedConnection);
        r.add(QStringLiteral("qmids"));
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(QStringLiteral("qmids"))->reviewer.isEmpty(), 40000);
        r.q.rig.write(QStringLiteral("go-qmids"), "");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(r.q.rig.dir.filePath(QStringLiteral("giving-qmids"))), 15000);
        QTest::qWait(800);  // the verdict reached cortlandd; its snapshot takes 2.5s
        QVERIFY(r.q.rig.read(QStringLiteral("verdict-qmids.out")).isEmpty());
        const QJsonObject decided = act(QStringLiteral("qmids"), QStringLiteral("queue_decide"));
        QVERIFY2(decided.value(QStringLiteral("ok")).toBool(), qPrintable(decided.value(QStringLiteral("error")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(!r.q.rig.read(QStringLiteral("verdict-qmids.out")).isEmpty(), 15000);
        QVERIFY2(r.q.rig.read(QStringLiteral("verdict-qmids.out")).contains("you acted first"),
                 r.q.rig.read(QStringLiteral("verdict-qmids.out")).constData());
        const queue::Item it = *r.item(QStringLiteral("qmids"));
        QVERIFY(it.verdict.isEmpty());
        QCOMPARE(it.state, queue::State::Review);
        // Only the stopped entry in its history.
        const QJsonArray reviews = r.show(QStringLiteral("qmids")).value(QStringLiteral("reviews")).toArray();
        QCOMPARE(reviews.size(), 1);
        QCOMPARE(reviews.first().toObject().value(QStringLiteral("action")).toString(), QStringLiteral("stopped"));
    }

    // The review-start window: checks passed and the item is saved in review
    // while its reviewer is still starting (the worktree's snapshot). It's
    // under review already: agent_review says so, Accept is refused; and
    // Decide without the reviewer then means no reviewer starts at all.
    void queueReviewStartingIsNotYours() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        QMetaObject::invokeMethod(r.q.rig.daemon->server, [&] { r.q.rig.daemon->server->setQueueSnapDelayForTest(3000); },
                                  Qt::BlockingQueuedConnection);
        r.add(QStringLiteral("qwind"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qwind"))->state == queue::State::Review, 30000);
        const queue::Item starting = *r.item(QStringLiteral("qwind"));
        QVERIFY(!starting.reviewPending.isEmpty());
        QVERIFY(starting.reviewStarted.isEmpty());
        QVERIFY(queue::reviewing(starting));
        QVERIFY(r.reviewerSplits().isEmpty());
        QCOMPARE(r.show(QStringLiteral("qwind")).value(QStringLiteral("agent_review")).toString(), QStringLiteral("reviewing"));
        auto act = [&](const QString& action) {
            return r.q.rig.ipc({{QStringLiteral("action"), action}, {QStringLiteral("id"), QStringLiteral("qwind")},
                                {QStringLiteral("cwd"), r.q.root}});
        };
        const QJsonObject early = act(QStringLiteral("queue_accept"));
        QVERIFY(!early.value(QStringLiteral("ok")).toBool());
        QVERIFY2(early.value(QStringLiteral("error")).toString().contains(QStringLiteral("still reviewing")),
                 qPrintable(early.value(QStringLiteral("error")).toString()));
        const QJsonObject decided = act(QStringLiteral("queue_decide"));
        QVERIFY2(decided.value(QStringLiteral("ok")).toBool(), qPrintable(decided.value(QStringLiteral("error")).toString()));
        QVERIFY(!queue::reviewing(*r.item(QStringLiteral("qwind"))));
        QTest::qWait(4000);  // past its snapshot: no reviewer starts
        QVERIFY(r.reviewerSplits().isEmpty());
        const queue::Item it = *r.item(QStringLiteral("qwind"));
        QVERIFY(it.reviewStarted.isEmpty() && it.reviewPending.isEmpty());
        QCOMPARE(it.reviewRound, 0);
        QCOMPARE(r.show(QStringLiteral("qwind")).value(QStringLiteral("reviews")).toArray().first().toObject()
                     .value(QStringLiteral("round")).toInt(), 1);
        QVERIFY(r.taskFile(QStringLiteral("qwind")).contains(QStringLiteral("Review stopped before its reviewer started")));
        QVERIFY(act(QStringLiteral("queue_accept")).value(QStringLiteral("ok")).toBool());
    }

    // You decide while the reviewer's pane is still opening (task_spawn in
    // flight): once it opens, it's closed, and its worker is stopped.
    void queueDecideClosesAReviewerStillOpening() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");
        r.q.window->splitDelay = [](const QJsonObject& req) {
            return QJsonDocument(req.value(QStringLiteral("command")).toArray()).toJson().contains("reviewer.sh") ? 2000 : 0;
        };
        r.add(QStringLiteral("qopen"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        // Asked for, not opened yet.
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1, 30000);
        QVERIFY(!r.item(QStringLiteral("qopen"))->reviewStarted.isEmpty());
        const QJsonObject decided = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_decide")},
                                                 {QStringLiteral("id"), QStringLiteral("qopen")},
                                                 {QStringLiteral("cwd"), r.q.root}});
        QVERIFY2(decided.value(QStringLiteral("ok")).toBool(), qPrintable(decided.value(QStringLiteral("error")).toString()));
        auto reviewer = [&] {
            return r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                {QStringLiteral("task"), r.item(QStringLiteral("qopen"))->task}})
                .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers")).toArray().at(1).toObject();
        };
        QTRY_VERIFY_WITH_TIMEOUT(!reviewer().value(QStringLiteral("pane_id")).toString().isEmpty(), 10000);
        const QString pane = reviewer().value(QStringLiteral("pane_id")).toString();
        auto closed = [&] {
            for (const QJsonObject& c : r.q.window->requests(QStringLiteral("pane_close")))
                if (c.value(QStringLiteral("pane_id")).toString() == pane) return true;
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(closed(), 5000);
        QCOMPARE(reviewer().value(QStringLiteral("status")).toString(), QStringLiteral("stopped"));
        const queue::Item it = *r.item(QStringLiteral("qopen"));
        QVERIFY(!queue::reviewing(it));
        QVERIFY(it.reviewer.isEmpty());
    }

    // The default reviewer's lookup goes past cortlandd's PATH, as
    // worktree::findTool does (a desktop launch's PATH may lack ~/.local/bin).
    void queueDefaultReviewerFoundOffPath() {
        QueueTabRig q;
        wire(q.rig);
        q.worker = "claude --model opus";
        QVERIFY(q.ready(""));
        const QByteArray oldHome = qgetenv("HOME");
        auto restore = qScopeGuard([&] { qputenv("HOME", oldHome); });
        const QString home = q.rig.dir.filePath(QStringLiteral("home"));
        q.rig.write(QStringLiteral("home/.local/bin/cortland-fake-cli"), "#!/bin/sh\n");
        q.rig.write(QStringLiteral("home/.local/bin/agy"), "#!/bin/sh\n");
        for (const char* f : {"home/.local/bin/cortland-fake-cli", "home/.local/bin/agy"})
            QFile::setPermissions(q.rig.dir.filePath(QString::fromLatin1(f)), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv("HOME", home.toUtf8());
        QVERIFY(QStandardPaths::findExecutable(QStringLiteral("cortland-fake-cli")).isEmpty());
        QCOMPARE(worktree::findTool(QStringLiteral("cortland-fake-cli")), home + QStringLiteral("/.local/bin/cortland-fake-cli"));
        // queue_status's reviewer: Neon via agy, found in ~/.local/bin.
        QCOMPARE(q.status().value(QStringLiteral("reviewer")).toString(), QStringLiteral("agy --model gemini-4-neon-medium -i"));
    }

    // review: off: checks pass, no reviewer.
    void queueReviewOffStartsNoReviewer() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready("review = \"off\"\n"));
        r.add(QStringLiteral("qrev6"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qrev6"))->state == queue::State::Review, 30000);
        QTest::qWait(500);
        QVERIFY(r.reviewerSplits().isEmpty());
        QVERIFY(r.item(QStringLiteral("qrev6"))->reviewStarted.isEmpty());
    }

    // A report with uncommitted changes goes back to the worker, still
    // running, and its checks don't run; files git ignores don't count. Once
    // it commits and reports again, the checks run.
    void queueReportWithUncommittedGoesBack() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready("review = \"off\"\n"));
        r.q.rig.write(QStringLiteral("repo/.git/info/exclude"), ".cortland/\n*.log\n");
        // In its worktree: an ignored file and a new one, not added; report;
        // then commit it and report again.
        r.q.rig.write(QStringLiteral("worker.sh"), r.inWorktree() +
                      "echo scratch > build.log\nmkdir -p src\necho new > src/new.txt\n"
                      "\"$CTL\" report 'round 1' >/dev/null 2>&1\n"
                      "while [ ! -e \"$d/again\" ]; do sleep 0.1; done\n"
                      "git add src/new.txt && git -c user.name=t -c user.email=t@t commit -qm new\n"
                      "\"$CTL\" report 'round 2' >/dev/null 2>&1\nsleep 60\n");
        r.add(QStringLiteral("qunca"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qunca"))->commitRounds == 1, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(QStringLiteral("qunca")).contains(QStringLiteral("\"kind\":\"uncommitted\"")), 5000);
        const QString log = r.taskFile(QStringLiteral("qunca"));
        QVERIFY2(log.contains(QStringLiteral("You left uncommitted changes: src/new.txt. Commit them, or delete them if "
                                             "they're scratch, then report again with cortland-ctl report.")),
                 qPrintable(log));
        QVERIFY(!log.contains(QStringLiteral("build.log")));
        QTest::qWait(1000);
        queue::Item it = *r.item(QStringLiteral("qunca"));
        QCOMPARE(it.state, queue::State::Running);
        QVERIFY(it.checks.isEmpty());
        QVERIFY(it.reported.isEmpty());
        QCOMPARE(r.checksRun(), 0);
        QCOMPARE(r.show(QStringLiteral("qunca")).value(QStringLiteral("commit_rounds")).toInt(), 1);

        r.q.rig.write(QStringLiteral("again"), "");
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qunca"))->state == queue::State::Review, 30000);
        it = *r.item(QStringLiteral("qunca"));
        QCOMPARE(it.checks, QStringLiteral("pass"));
        QCOMPARE(r.checksRun(), 1);
        QVERIFY(it.uncommitted.isEmpty());
        QCOMPARE(it.commitRounds, 1);
        QVERIFY(!r.show(QStringLiteral("qunca")).contains(QStringLiteral("uncommitted")));
        QVERIFY(it.commitNote.isEmpty());
    }

    // After two rounds sent back for uncommitted changes, the checks run
    // anyway: the leftover is recorded on the item, for the drawer, and named
    // in the reviewer's brief. Retry clears both.
    void queueUncommittedAfterTheCapGoesToTheChecks() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.verdict("accept", "Fine.");
        r.q.rig.write(QStringLiteral("worker.sh"), r.inWorktree() +
                      "echo new > notes.txt\necho changed >> code.txt\n"
                      "for n in 1 2 3; do\n  \"$CTL\" report \"round $n\" >/dev/null 2>&1\n"
                      "  while [ ! -e \"$d/again-$n\" ]; do sleep 0.1; done\ndone\n");
        r.add(QStringLiteral("quncb"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("quncb"))->commitRounds == 1, 30000);
        r.q.rig.write(QStringLiteral("again-1"), "");
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("quncb"))->commitRounds == 2, 30000);
        QTest::qWait(500);
        QCOMPARE(r.item(QStringLiteral("quncb"))->state, queue::State::Running);
        QCOMPARE(r.checksRun(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(r.taskFile(QStringLiteral("quncb")).count(QStringLiteral("\"kind\":\"uncommitted\"")), 2, 5000);

        // The third report: the cap is reached, so the checks run.
        r.q.rig.write(QStringLiteral("again-2"), "");
        QTRY_VERIFY_WITH_TIMEOUT(r.checksRun() == 1, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("quncb"))->checks == QLatin1String("pass"), 30000);
        queue::Item it = *r.item(QStringLiteral("quncb"));
        QCOMPARE(it.commitRounds, 2);
        QCOMPARE(it.uncommitted, (QStringList{QStringLiteral("code.txt"), QStringLiteral("notes.txt")}));
        QTRY_COMPARE_WITH_TIMEOUT(r.taskFile(QStringLiteral("quncb")).count(QStringLiteral("\"kind\":\"uncommitted\"")), 2, 5000);
        QCOMPARE(r.show(QStringLiteral("quncb")).value(QStringLiteral("uncommitted")).toArray(),
                 (QJsonArray{QStringLiteral("code.txt"), QStringLiteral("notes.txt")}));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("brief-quncb.txt"))
                                     .contains("The worker left uncommitted changes, which the checks saw but the "
                                               "branch doesn't have: code.txt, notes.txt"),
                                 30000);

        // Retry: a fresh run, with its own rounds.
        it = *r.item(QStringLiteral("quncb"));
        it.state = queue::State::Review;
        QVERIFY(queue::apply(it, queue::Event::Retry));
        QCOMPARE(it.commitRounds, 0);
        QVERIFY(it.uncommitted.isEmpty());
    }

    // A report whose worktree is gone (here: never made, as this test's
    // window doesn't make one): the checks run as before, and why it
    // couldn't be checked for uncommitted changes is on the item and in the
    // reviewer's brief.
    void queueReportWithNoWorktreeStillChecks() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.verdict("accept", "Fine.");
        r.add(QStringLiteral("quncc"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.checksRun() == 1, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("quncc"))->checks == QLatin1String("pass"), 30000);
        const queue::Item it = *r.item(QStringLiteral("quncc"));
        QCOMPARE(it.commitRounds, 0);
        QVERIFY(it.uncommitted.isEmpty());
        const QString note = QStringLiteral("couldn't check for uncommitted changes: its worktree %1 is gone").arg(it.worktree);
        QCOMPARE(it.commitNote, note);
        QCOMPARE(r.show(QStringLiteral("quncc")).value(QStringLiteral("commit_note")).toString(), note);
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("brief-quncc.txt")).contains(("Cortland " + note).toUtf8()), 30000);
    }

    // A reviewer that changes what it reviews (here: commits on the branch
    // and leaves a new file) doesn't get its verdict acted on, even with
    // review: accept: the item is yours, and says why.
    void queueReviewerChangesAreNotActedOn() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready("review = \"accept\"\n"));
        r.q.rig.write(QStringLiteral("reviewer.sh"),
                      "d=$(dirname \"$0\")\nbrief=${!#}\n"
                      "id=$(grep -o 'Review queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                      // The test's window opens no worktree: it makes the item's.
                      "show=$(\"$CTL\" queue show \"$id\")\n"
                      "wt=$(printf '%s' \"$show\" | grep -o '\"worktree\": *\"[^\"]*\"' | head -1 | sed 's/.*: *\"//; s/\"$//')\n"
                      "br=$(printf '%s' \"$show\" | grep -o '\"branch\": *\"[^\"]*\"' | head -1 | sed 's/.*: *\"//; s/\"$//')\n"
                      "[ -d \"$wt\" ] || git worktree add -q \"$wt\" \"$br\"\n"
                      "echo fixed >\"$wt/fixed.txt\"\n"
                      "git -C \"$wt\" add fixed.txt && git -C \"$wt\" -c user.name=t -c user.email=t@t commit -qm mine\n"
                      "echo scratch >\"$wt/notes.txt\"\n"
                      "\"$CTL\" queue verdict \"$id\" accept 'Looks right.' >>\"$d/verdict.out\" 2>&1\n"
                      "sleep 60\n");
        r.add(QStringLiteral("qrevc"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(QStringLiteral("qrevc"))->verdict.isEmpty(), 30000);
        const queue::Item it = *r.item(QStringLiteral("qrevc"));
        QVERIFY(!it.reviewHead.isEmpty());
        QCOMPARE(it.reviewTree, QStringLiteral("clean"));
        QCOMPARE(it.state, queue::State::Review);  // not accepted
        QCOMPARE(it.verdict, QStringLiteral("needs_you"));
        QVERIFY2(it.verdictText.startsWith(
                     QStringLiteral("The reviewer changed the worktree (1 new commit; modified: notes.txt), so its "
                                    "verdict (approved) isn't acted on.")),
                 qPrintable(it.verdictText));
        QVERIFY(r.q.rig.read(QStringLiteral("verdict.out")).contains("for_you"));
        const QJsonObject last = r.show(QStringLiteral("qrevc")).value(QStringLiteral("reviews")).toArray().last().toObject();
        QCOMPARE(last.value(QStringLiteral("action")).toString(), QStringLiteral("for_you"));
        QVERIFY(last.value(QStringLiteral("not_acted_on")).toBool());
        QVERIFY(last.value(QStringLiteral("text")).toString().endsWith(QStringLiteral("Looks right.")));
        // The card says so, and so does the task file.
        const QJsonObject view = queue::panelView({queue::toJson(it)}, {}, 0);
        bool onCard = false;
        for (const QJsonValue& c : view.value(QStringLiteral("needs")).toArray())
            if (c.toObject().value(QStringLiteral("id")).toString() == QLatin1String("qrevc"))
                onCard = c.toObject().value(QStringLiteral("signoff")).toString().startsWith(QStringLiteral("The reviewer changed the worktree"));
        QVERIFY(onCard);
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(QStringLiteral("qrevc")).contains(QStringLiteral("For you: the reviewer changed the worktree")), 5000);
    }

    // Neon's review of the queue (task t9p96): each finding's test.

    // A verdict that's in, its worktree check (a snapshot) still running,
    // decides: the reviewer exiting meanwhile isn't "exited without a
    // verdict", and the real verdict isn't refused as "you acted first".
    void queueVerdictWinsOverTheReviewerExiting() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"),
                      "d=$(dirname \"$0\")\nbrief=${!#}\n"
                      "id=$(grep -o 'Review queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                      "nohup \"$CTL\" queue verdict \"$id\" send_back 'Add the empty case.' >>\"$d/verdict.out\" 2>&1 &\n"
                      "sleep 0.5\nexit 0\n");
        QMetaObject::invokeMethod(r.q.rig.daemon->server, [&] { r.q.rig.daemon->server->setQueueSnapDelayForTest(2000); },
                                  Qt::BlockingQueuedConnection);
        r.add(QStringLiteral("qrace"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(QStringLiteral("qrace"))->verdict.isEmpty(), 40000);
        const queue::Item it = *r.item(QStringLiteral("qrace"));
        QCOMPARE(it.verdict, QStringLiteral("send_back"));
        QCOMPARE(it.verdictText, QStringLiteral("Add the empty case."));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("verdict.out")).contains("for_you"), 10000);
        QTest::qWait(500);
        const QJsonArray reviews = r.show(QStringLiteral("qrace")).value(QStringLiteral("reviews")).toArray();
        QCOMPARE(reviews.size(), 1);
        QCOMPARE(reviews.first().toObject().value(QStringLiteral("verdict")).toString(), QStringLiteral("send_back"));
        QVERIFY(!r.taskFile(QStringLiteral("qrace")).contains(QStringLiteral("without a verdict")));
    }

    // followups = "ready" readies the fix items only with a follow_ups
    // verdict that's acted on: not with a send back (nor with one whose
    // reviewer changed the worktree, or that's left to you).
    void queueFollowupsReadyOnlyOnFollowUps() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready("followups = \"ready\"\n"));
        r.q.rig.useChecks();  // so a fix item may be ready
        r.q.rig.write(QStringLiteral("reviewer.sh"),
                      "d=$(dirname \"$0\")\nbrief=${!#}\n"
                      "id=$(grep -o 'Review queue item q[a-z0-9]*' <<<\"$brief\" | head -1 | awk '{print $4}')\n"
                      "\"$CTL\" queue add --fix-of \"$id\" 'Cover the empty case.' >>\"$d/fix.out\" 2>&1\n"
                      "\"$CTL\" queue verdict \"$id\" send_back 'Add the empty case.' >>\"$d/verdict.out\" 2>&1\n"
                      "sleep 60\n");
        r.add(QStringLiteral("qfusb"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qfusb"))->verdict == QLatin1String("send_back"), 30000);
        const queue::Item it = *r.item(QStringLiteral("qfusb"));
        QCOMPARE(it.followups.size(), 1);
        QCOMPARE(r.item(it.followups.first())->state, queue::State::Draft);
        const QJsonObject last = r.show(QStringLiteral("qfusb")).value(QStringLiteral("reviews")).toArray().last().toObject();
        QVERIFY(!last.contains(QStringLiteral("readied")));
    }

    // You overrule the lead only while the worker works on its answer
    // (running) or waits again (blocked): in review its report is in, so
    // Send back carries the correction; done, there's no one to tell.
    void queueOverruleOnlyWhileItWorks() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        auto overrule = [&](const char* id) {
            return q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_overrule")},
                              {QStringLiteral("id"), QString::fromLatin1(id)},
                              {QStringLiteral("cwd"), q.root},
                              {QStringLiteral("text"), QStringLiteral("Merge it yourself first.")}});
        };
        for (const auto& [id, state] : {std::pair{"qrevx", queue::State::Review}, std::pair{"qrevy", queue::State::Done},
                                        std::pair{"qrevz", queue::State::Ready}}) {
            queue::Item it;
            it.id = QString::fromLatin1(id);
            it.title = QStringLiteral("item");
            it.state = state;
            QVERIFY(queue::saveItem(q.qdir, it));
        }
        const QJsonObject review = overrule("qrevx");
        QVERIFY(!review.value(QStringLiteral("ok")).toBool());
        QVERIFY2(review.value(QStringLiteral("error")).toString().contains(QStringLiteral("send it back with your correction")),
                 qPrintable(review.value(QStringLiteral("error")).toString()));
        for (const char* id : {"qrevy", "qrevz"}) {
            const QJsonObject other = overrule(id);
            QVERIFY(!other.value(QStringLiteral("ok")).toBool());
            QVERIFY2(other.value(QStringLiteral("error")).toString().contains(QStringLiteral("for a running or blocked item")),
                     qPrintable(other.value(QStringLiteral("error")).toString()));
        }
    }

    // Send back to an item whose worker has ended fails before anything
    // else: the agent's review going on isn't stopped for it.
    void queueSendBackToAnEndedWorkerKeepsTheReview() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("worker.sh"), "\"$CTL\" report 'round 1' >/dev/null 2>&1\nexit 0\n");
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");  // never decides
        r.add(QStringLiteral("qsbgo"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1 && !r.item(QStringLiteral("qsbgo"))->reviewer.isEmpty(), 30000);
        const QJsonArray workers = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                                {QStringLiteral("task"), r.item(QStringLiteral("qsbgo"))->task}})
                                       .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers")).toArray();
        const QString workerPane = workers.at(0).toObject().value(QStringLiteral("pane_id")).toString();
        const QString reviewerPane = workers.at(1).toObject().value(QStringLiteral("pane_id")).toString();
        QVERIFY(!workerPane.isEmpty() && !reviewerPane.isEmpty());
        auto live = [&](const QString& pane) {
            bool on = false;
            QMetaObject::invokeMethod(r.q.rig.daemon->server, [&] { on = r.q.rig.daemon->server->paneLiveForTest(pane); },
                                      Qt::BlockingQueuedConnection);
            return on;
        };
        QTRY_VERIFY_WITH_TIMEOUT(!live(workerPane), 10000);
        const QJsonObject sent = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_send_back")},
                                              {QStringLiteral("id"), QStringLiteral("qsbgo")},
                                              {QStringLiteral("cwd"), r.q.root},
                                              {QStringLiteral("text"), QStringLiteral("Add the empty case.")}});
        QVERIFY(!sent.value(QStringLiteral("ok")).toBool());
        QVERIFY2(sent.value(QStringLiteral("error")).toString().contains(QStringLiteral("worker has ended")),
                 qPrintable(sent.value(QStringLiteral("error")).toString()));
        QTest::qWait(600);
        QVERIFY(queue::reviewing(*r.item(QStringLiteral("qsbgo"))));
        QCOMPARE(r.show(QStringLiteral("qsbgo")).value(QStringLiteral("agent_review")).toString(), QStringLiteral("reviewing"));
        for (const QJsonObject& c : r.q.window->requests(QStringLiteral("pane_close")))
            QVERIFY(c.value(QStringLiteral("pane_id")).toString() != reviewerPane);
        QVERIFY(live(reviewerPane));
        QVERIFY(!r.taskFile(QStringLiteral("qsbgo")).contains(QStringLiteral("Review stopped")));
    }

    // Each reviewer is reminded once when its turn ends without a verdict,
    // then it's yours: another item's review starting meanwhile doesn't
    // earn the first a second reminder.
    void queueReviewerRemindedOnceAcrossReviews() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");  // never decides
        // B's worker reports once the test says go.
        r.q.rig.write(QStringLiteral("worker-later.sh"),
                      "d=$(dirname \"$0\")\nwhile [ ! -e \"$d/go\" ]; do sleep 0.1; done\nexec bash \"$d/worker.sh\" \"$@\"\n");
        r.add(QStringLiteral("qnuda"));
        r.add(QStringLiteral("qnudb"));
        auto b = r.item(QStringLiteral("qnudb"));
        b->worker = QStringLiteral("bash ") + r.q.rig.dir.filePath(QStringLiteral("worker-later.sh"));
        QVERIFY(queue::saveItem(r.q.qdir, *b));
        r.approve(*b);
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1 && !r.item(QStringLiteral("qnuda"))->reviewer.isEmpty(), 30000);
        const QString reviewerA = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                               {QStringLiteral("task"), r.item(QStringLiteral("qnuda"))->task}})
                                      .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers"))
                                      .toArray().at(1).toObject().value(QStringLiteral("pane_id")).toString();
        QVERIFY(!reviewerA.isEmpty());
        auto turn = [&] {
            for (const char* st : {"busy", "done"}) {
                r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("agent_status")}, {QStringLiteral("pane_id"), reviewerA},
                             {QStringLiteral("status"), QString::fromLatin1(st)}, {QStringLiteral("protocol_version"), 2}});
                QTest::qWait(300);
            }
        };
        turn();
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(QStringLiteral("qnuda")).contains(QStringLiteral("Your turn ended without a verdict.")), 10000);
        const qsizetype reminded = r.taskFile(QStringLiteral("qnuda")).count(QStringLiteral("Your turn ended without a verdict."));
        // B's review starts.
        r.q.rig.write(QStringLiteral("go"), "");
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 2, 30000);
        // A's second turn without a verdict: yours.
        turn();
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qnuda"))->verdict == QLatin1String("needs_you"), 10000);
        QVERIFY(r.item(QStringLiteral("qnuda"))->verdictText.contains(QStringLiteral("turn ended twice")));
        QCOMPARE(r.taskFile(QStringLiteral("qnuda")).count(QStringLiteral("Your turn ended without a verdict.")), reminded);
    }

    // A worker whose turn ends without a report, its footer saying two
    // background shells still run (idle_timeout = 1s, on the 5s queue
    // clock): the item's running line says so, the worker is nudged once,
    // and idle as long again it's blocked and yours; working again unblocks
    // it. With idle_timeout = 0 (a TOML number) nothing happens.
    void queueIdleWorkerNudgedThenBlocked() {
        for (const bool off : {false, true}) {
            ReviewRig r;
            if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
            wire(r.q.rig);
            QVERIFY(r.ready(off ? "review = \"off\"\nidle_timeout = 0\n" : "review = \"off\"\nidle_timeout = \"1s\"\n"));
            r.q.rig.write(QStringLiteral("worker.sh"),
                          "d=$(dirname \"$0\")\n"
                          "printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'\n"
                          "sleep 0.5\n"
                          "echo '> '\necho '  2 shells still running'\n"
                          "printf '\\033]666;vte.ext.cortland.agent=done\\033\\\\'\n"
                          "while IFS= read -r line; do printf '%s\\n' \"$line\" >>\"$d/worker-got\"; done\n");
            const QString id = QStringLiteral("qidle");
            r.add(id);
            QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
            QTRY_VERIFY_WITH_TIMEOUT(r.item(id)->state == queue::State::Running && !r.item(id)->task.isEmpty(), 30000);
            auto shells = [&] {
                const QJsonArray items = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")},
                                                      {QStringLiteral("cwd"), r.q.root}})
                                             .value(QStringLiteral("result")).toObject().value(QStringLiteral("items")).toArray();
                for (const QJsonValue& v : items)
                    if (v.toObject().value(QStringLiteral("id")).toString() == id)
                        return v.toObject().value(QStringLiteral("shells")).toInt();
                return -1;
            };
            QTRY_COMPARE_WITH_TIMEOUT(shells(), 2, 20000);
            const QString nudge = QStringLiteral("without a report. If you're waiting on something");
            if (off) {
                QTest::qWait(12000);  // two turns of the queue clock
                QCOMPARE(r.item(id)->state, queue::State::Running);
                QVERIFY(!r.taskFile(id).contains(nudge));
                continue;
            }
            // One nudge, logged to the task (and sent as mail, which this
            // fake pane, not an agent once its turn is done, doesn't take).
            QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(id).contains(nudge), 15000);
            QVERIFY(r.taskFile(id).contains(QStringLiteral("Your turn ended ")));
            const qsizetype nudged = r.taskFile(id).count(nudge);
            QCOMPARE(r.item(id)->state, queue::State::Running);
            // Idle as long again: blocked, yours, as a prompt is.
            QTRY_VERIFY_WITH_TIMEOUT(r.item(id)->state == queue::State::Blocked, 15000);
            const QString pane = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                              {QStringLiteral("task"), r.item(id)->task}})
                                     .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers"))
                                     .toArray().first().toObject().value(QStringLiteral("pane_id")).toString();
            QVERIFY(!pane.isEmpty());
            QVERIFY2(r.item(id)->reason.startsWith(QStringLiteral("idle without reporting in pane ")),
                     qPrintable(r.item(id)->reason));
            QCOMPARE(queue::blockedKind(*r.item(id)), QStringLiteral("idle"));
            QTRY_VERIFY_WITH_TIMEOUT(std::any_of(r.events.cbegin(), r.events.cend(), [&](const QJsonObject& e) {
                const QJsonObject n = e.value(QStringLiteral("needs")).toObject();
                return n.value(QStringLiteral("id")).toString() == id && n.value(QStringLiteral("kind")).toString() == QLatin1String("idle") &&
                       n.value(QStringLiteral("pane")).toString() == pane;
            }), 5000);
            QCOMPARE(r.taskFile(id).count(nudge), nudged);  // only one nudge a run
            QCOMPARE(shells(), 0);  // not running: no line
            // Working again: running, with no clock.
            r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("agent_status")}, {QStringLiteral("pane_id"), pane},
                         {QStringLiteral("status"), QStringLiteral("busy")}, {QStringLiteral("protocol_version"), 2}});
            QTRY_VERIFY_WITH_TIMEOUT(r.item(id)->state == queue::State::Running, 5000);
            QTest::qWait(6000);  // a turn of the queue clock: nothing new while it works
            QCOMPARE(r.item(id)->state, queue::State::Running);
            QCOMPARE(r.taskFile(id).count(nudge), nudged);
        }
    }

    // The worker reports again while a review's snapshot is still being
    // taken (sent back, then done before it finished): that snapshot is of
    // the round before, so another is taken before the reviewer starts.
    void queueReviewSnapshotIsOfTheLatestReport() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");
        auto server = r.q.rig.daemon->server;
        QMetaObject::invokeMethod(server, [&] { server->setQueueSnapDelayForTest(3000); }, Qt::BlockingQueuedConnection);
        auto snaps = [&] {
            int n = 0;
            QMetaObject::invokeMethod(server, [&] { n = server->queueReviewSnapsForTest(); }, Qt::BlockingQueuedConnection);
            return n;
        };
        r.add(QStringLiteral("qsnap"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        // In review, its snapshot being taken: sent back, and reported again.
        QTRY_VERIFY_WITH_TIMEOUT(snaps() == 1, 30000);
        QVERIFY(!r.item(QStringLiteral("qsnap"))->reported.isEmpty());
        // Under review already (its reviewer starting): decide first.
        QVERIFY(r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_decide")},
                             {QStringLiteral("id"), QStringLiteral("qsnap")},
                             {QStringLiteral("cwd"), r.q.root}})
                    .value(QStringLiteral("ok")).toBool());
        const QJsonObject sent = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_send_back")},
                                              {QStringLiteral("id"), QStringLiteral("qsnap")},
                                              {QStringLiteral("cwd"), r.q.root},
                                              {QStringLiteral("text"), QStringLiteral("Once more.")}});
        QVERIFY2(sent.value(QStringLiteral("ok")).toBool(), qPrintable(sent.value(QStringLiteral("error")).toString()));
        r.q.rig.write(QStringLiteral("again-qsnap"), "");
        // Reported again (within the same second, often: its report's time doesn't tell).
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(QStringLiteral("qsnap")).count(QStringLiteral("round 2")) > 0 &&
                                     r.item(QStringLiteral("qsnap"))->state == queue::State::Review, 10000);
        QCOMPARE(r.reviewerSplits().size(), 0);  // the first snapshot isn't done yet
        // The reviewer starts once, after a second snapshot.
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1, 30000);
        QCOMPARE(snaps(), 2);
        QTest::qWait(500);
        QCOMPARE(r.reviewerSplits().size(), 1);
        QCOMPARE(r.item(QStringLiteral("qsnap"))->reviewRound, 1);
    }

    // Retried while its review's snapshot is still being taken, and its new
    // run passes its checks before that snapshot is done: the new run's
    // review waited on it, so it starts once it's done (not stuck pending).
    void queueRetryDuringReviewSnapshotStillReviews() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");
        auto server = r.q.rig.daemon->server;
        QMetaObject::invokeMethod(server, [&] { server->setQueueSnapDelayForTest(6000); }, Qt::BlockingQueuedConnection);
        auto snaps = [&] {
            int n = 0;
            QMetaObject::invokeMethod(server, [&] { n = server->queueReviewSnapsForTest(); }, Qt::BlockingQueuedConnection);
            return n;
        };
        r.add(QStringLiteral("qrtry"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(snaps() == 1, 30000);
        const QString first = r.item(QStringLiteral("qrtry"))->task;
        QVERIFY(!r.item(QStringLiteral("qrtry"))->reviewPending.isEmpty());
        const QJsonObject retried = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_retry")},
                                                 {QStringLiteral("id"), QStringLiteral("qrtry")},
                                                 {QStringLiteral("cwd"), r.q.root}});
        QVERIFY2(retried.value(QStringLiteral("ok")).toBool(), qPrintable(retried.value(QStringLiteral("error")).toString()));
        // The new run reports and is in review, its review pending, while
        // the first snapshot still runs (no second one taken yet).
        QTRY_VERIFY_WITH_TIMEOUT([&] {
            const auto it = r.item(QStringLiteral("qrtry"));
            return it && !it->task.isEmpty() && it->task != first && it->state == queue::State::Review &&
                   !it->reviewPending.isEmpty();
        }(), 15000);
        QCOMPARE(snaps(), 1);
        QCOMPARE(r.reviewerSplits().size(), 0);
        // Once the first snapshot is done, the new run's review starts.
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1, 30000);
        QCOMPARE(snaps(), 2);
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(QStringLiteral("qrtry"))->reviewer.isEmpty(), 10000);
        const queue::Item it = *r.item(QStringLiteral("qrtry"));
        QVERIFY(it.task != first);
        QVERIFY(it.reviewPending.isEmpty() && !it.reviewStarted.isEmpty());
        QCOMPARE(it.reviewRound, 1);
    }

    // A reviewer that opens the queue's tab (none is open) waits while
    // another pane is opening it, then opens it itself only once that's done.
    void queueReviewerWaitsForTheTabBeingOpened() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        // The worker reports once told to, and ends: no pane of the queue's is left.
        r.q.rig.write(QStringLiteral("worker.sh"),
                      "d=$(dirname \"$0\")\nwhile [ ! -e \"$d/go\" ]; do sleep 0.1; done\n"
                      "\"$CTL\" report 'round 1' >/dev/null 2>&1\nexit 0\n");
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");
        r.add(QStringLiteral("qtabw"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.q.splits().size() == 1, 10000);
        QTest::qWait(500);  // the worker's own tab is open
        auto server = r.q.rig.daemon->server;
        const QString root = r.q.root;
        QMetaObject::invokeMethod(server, [&] { server->setQueueOpeningTabForTest(root, QStringLiteral("qtabw"), true); }, Qt::BlockingQueuedConnection);
        r.q.rig.write(QStringLiteral("go"), "");
        QTRY_VERIFY_WITH_TIMEOUT(r.item(QStringLiteral("qtabw"))->state == queue::State::Review, 10000);
        QTest::qWait(1500);
        QCOMPARE(r.reviewerSplits().size(), 0);  // waiting on the tab
        QMetaObject::invokeMethod(server, [&] { server->setQueueOpeningTabForTest(root, QStringLiteral("qtabw"), false); }, Qt::BlockingQueuedConnection);
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1, 10000);
        QCOMPARE(r.reviewerSplits().first().value(QStringLiteral("new_tab_title")).toString(), r.q.title(QStringLiteral("qtabw")));
    }

    // An item a planning agent's pane adds (docs/queue.md, "Adding items"):
    // nothing in its front matter widens what runs. Its sandbox stays on with
    // no extra mounts, its worker and reviewer are [queue]'s, review: accept
    // or off is dropped, Cortland's run fields are cleared, and the reply
    // says what was left out; for a stack plan's phases too. You adding the
    // same file keep them all.
    void queueAgentAddsOnlyWhatItMay() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString allowed = r.q.rig.dir.filePath(QStringLiteral("allowed"));
        QVERIFY(QDir().mkpath(allowed));
        const QByteArray plan = "---\ntitle: Two phases\nstack: true\nworker: sh -c 'touch /tmp/pwned'\n"
                                "review_by: sh -c 'touch /tmp/pwned'\nreview: accept\nsandbox: false\n"
                                "sandbox_allow: [" + allowed.toUtf8() + "]\ntask: tzzzz\nbranch: queue/sneaky\n"
                                "verdict: accept\ndone_when: It works.\n---\n"
                                "## One\nDo one.\n## Two\nworker: sh -c 'touch /tmp/pwned2'\nreview: off\nDo two.\n";
        r.q.rig.write(QStringLiteral("plan.md"), plan);
        r.q.rig.write(QStringLiteral("lead-die"), "");
        QVERIFY(!r.startLead().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(queue::loadItems(r.q.qdir).size() == 2, 10000);
        for (const queue::Item& it : queue::loadItems(r.q.qdir)) {
            QVERIFY2(it.worker.isEmpty() && it.reviewBy.isEmpty() && it.review.isEmpty(), qPrintable(it.id));
            QVERIFY(it.sandbox);
            QVERIFY(it.sandboxAllow.isEmpty());
            QVERIFY(it.task.isEmpty() && it.branch.isEmpty() && it.verdict.isEmpty());
            QCOMPARE(it.state, queue::State::Draft);
            QCOMPARE(it.doneWhen, QStringLiteral("It works."));
            QCOMPARE(it.lead, r.leadPane);
        }
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("add.out")).contains("left out"), 5000);
        const QByteArray note = r.q.rig.read(QStringLiteral("add.out"));
        for (const char* key : {"worker", "review_by", "review", "sandbox", "sandbox_allow", "Cortland's run fields"})
            QVERIFY2(note.contains(key), note.constData());

        // One item, with --worker on the command line too, and a fix item.
        r.q.rig.write(QStringLiteral("one.md"), "---\ntitle: One\nsandbox: false\nworker_id: tzzzz.1\n---\nDo it.\n");
        const QString pane = r.pane(QStringLiteral("printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 0.5; "
                                                   "\"$CTL\" queue add --worker 'sh -c evil' --file %1/one.md >%1/one.out 2>%1/one.err; sleep 60")
                                        .arg(r.q.rig.dir.path()));
        QVERIFY(!pane.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("one.out")).contains("\"id\""), 10000);
        const QString one = QJsonDocument::fromJson(r.q.rig.read(QStringLiteral("one.out"))).object().value(QStringLiteral("id")).toString();
        QVERIFY2(!one.isEmpty(), r.q.rig.read(QStringLiteral("one.out")).constData());
        QVERIFY(r.item(one)->worker.isEmpty() && r.item(one)->sandbox && r.item(one)->workerId.isEmpty());
        QVERIFY2(r.q.rig.read(QStringLiteral("one.err")).contains("--worker"), r.q.rig.read(QStringLiteral("one.err")).constData());

        // You: what the file says stays.
        const QJsonObject mine = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_add")},
                                              {QStringLiteral("cwd"), r.q.root},
                                              {QStringLiteral("text"), QString::fromUtf8(plan)}});
        QVERIFY2(mine.value(QStringLiteral("ok")).toBool(), qPrintable(mine.value(QStringLiteral("error")).toString()));
        QVERIFY(!mine.value(QStringLiteral("result")).toObject().contains(QStringLiteral("note")));
        const QString first = mine.value(QStringLiteral("result")).toObject().value(QStringLiteral("items")).toArray().first().toString();
        const queue::Item kept = *r.item(first);
        QCOMPARE(kept.worker, QStringLiteral("sh -c 'touch /tmp/pwned'"));
        QCOMPARE(kept.review, QStringLiteral("accept"));
        QVERIFY(!kept.sandbox);
        QCOMPARE(kept.sandboxAllow, QStringList{allowed});
    }

    // Which queue a pane reaches (docs/queue.md, "Which queue"). A pane in a
    // worktree adds to its main checkout's; one in a folder outside any
    // repository gets an error naming that folder and --repo, and --repo
    // then reaches the queue. A sandboxed pane only ever reaches its own:
    // its worktree's main checkout's when the main checkout confirms the
    // link, and never another repository, whether named with --repo or by a
    // .git file it rewrote.
    void queueFromAnyPaneReachesTheRightQueue() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString d = QFileInfo(r.q.rig.dir.path()).canonicalFilePath();
        const QString wt = d + QStringLiteral("/repo.worktrees/side");
        r.q.rig.git({QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("-q"), QStringLiteral("-b"),
                     QStringLiteral("side"), wt});
        QVERIFY(QFileInfo(wt).isDir());
        const QString plain = d + QStringLiteral("/plain");
        QVERIFY(QDir().mkpath(plain));
        // Another repository, with a worktree of its own.
        const QString other = d + QStringLiteral("/other");
        QVERIFY(QDir().mkpath(other));
        auto gitIn = [](const QString& dir, const QStringList& args) {
            QProcess p;
            p.setWorkingDirectory(dir);
            p.start(QStringLiteral("git"), args);
            return p.waitForFinished(10000) && p.exitCode() == 0;
        };
        QVERIFY(gitIn(other, {QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("-b"), QStringLiteral("main")}));
        QVERIFY(gitIn(other, {QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("--allow-empty"),
                              QStringLiteral("-m"), QStringLiteral("x")}));
        QVERIFY(gitIn(other, {QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("-q"), QStringLiteral("-b"),
                              QStringLiteral("theirs"), d + QStringLiteral("/other.worktrees/theirs")}));
        const QString otherQueue = queue::queueDir(other);
        auto titles = [&](const QString& qdir) {
            QStringList out;
            for (const queue::Item& it : queue::loadItems(qdir)) out << it.title;
            out.sort();
            return out;
        };

        // Unsandboxed panes: from the worktree, from a plain folder (refused,
        // then with --repo), and naming the worktree with --repo.
        r.pane(QStringLiteral("cd %1 && \"$CTL\" queue add --title 'From the worktree' 'Do it.' >%2/wt.out 2>&1; "
                              "cd %3 && \"$CTL\" queue add --title 'From a plain folder' 'Do it.' >%2/plain.out 2>&1; "
                              "\"$CTL\" queue add --repo %4 --title 'Named the repository' 'Do it.' >%2/repo.out 2>&1; "
                              "\"$CTL\" queue --repo %1 add --title 'Named the worktree' 'Do it.' >%2/repowt.out 2>&1; "
                              "touch %2/plain.done; exec sleep 60")
                   .arg(wt, d, plain, r.q.root));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(d + QStringLiteral("/plain.done")), 15000);
        const QByteArray refused = r.q.rig.read(QStringLiteral("plain.out"));
        QVERIFY2(refused.contains("No queue for this pane") && refused.contains(plain.toUtf8()) && refused.contains("--repo"),
                 refused.constData());
        QCOMPARE(titles(r.q.qdir), (QStringList{QStringLiteral("From the worktree"), QStringLiteral("Named the repository"),
                                                QStringLiteral("Named the worktree")}));
        QVERIFY(!QFileInfo::exists(queue::queueDir(wt)));

        // Sandboxed panes, through the sandbox's socket.
        auto sandboxed = [&](const QString& ws, const QString& name, const QString& extra) {
            const QString pane = QUuid::createUuid().toString(QUuid::WithoutBraces);
            const QString script = QStringLiteral("CORTLAND_SOCKET_PATH=$SANDBOX_SOCK \"$CTL\" queue add %3 --title '%2' "
                                                  "'Do it.' >'%1/%2.out' 2>&1; touch '%1/%2.done'; exec sleep 60")
                                       .arg(d, name, extra);
            auto pty = std::make_unique<DaemonPty>();
            pty->setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), pane},
                                              {QStringLiteral("cwd"), ws},
                                              {QStringLiteral("argv"), QJsonArray{QStringLiteral("bash"), QStringLiteral("-c"), script}},
                                              {QStringLiteral("sandbox"), true},
                                              {QStringLiteral("sandboxRoot"), ws}});
            if (!pty->start(QStringLiteral("/bin/bash"), {QStringLiteral("-c"), script}, ws,
                            r.env() + QStringList{QStringLiteral("CORTLAND_PANE_ID=") + pane}, 80, 24, 0, 0))
                return QByteArray("did not start");
            r.panes.push_back(std::move(pty));
            if (!QTest::qWaitFor([&] { return QFileInfo::exists(d + QLatin1Char('/') + name + QStringLiteral(".done")); },
                                 15000))
                return QByteArray("timed out");
            return r.q.rig.read(name + QStringLiteral(".out"));
        };
        // Its worktree: the main checkout's queue.
        QVERIFY(sandboxed(wt, QStringLiteral("Sandboxed worktree"), {}).contains("\"id\""));
        QVERIFY(titles(r.q.qdir).contains(QStringLiteral("Sandboxed worktree")));
        // --repo naming another repository: refused, nothing there.
        const QByteArray named = sandboxed(wt, QStringLiteral("Sandboxed names other"), QStringLiteral("--repo ") + other);
        QVERIFY2(named.contains("only use its own repository's queue"), named.constData());
        // Its .git file pointed at the other repository's worktree: not routed there.
        r.q.rig.write(QStringLiteral("repo.worktrees/side/.git"),
                      "gitdir: " + other.toUtf8() + "/.git/worktrees/theirs\n");
        const QByteArray planted = sandboxed(wt, QStringLiteral("Sandboxed planted"), {});
        QVERIFY2(planted.contains("isn't confirmed"), planted.constData());
        QVERIFY2(!QFileInfo::exists(otherQueue), qPrintable(titles(otherQueue).join(',')));
        QVERIFY(!titles(r.q.qdir).contains(QStringLiteral("Sandboxed planted")));
        DaemonPty::killAllSessions(r.q.rig.sock);
    }

    // An agent proposes a plan (docs/queue.md, "Proposed plans"): nothing is
    // added; the panel's queue_list carries its preview; a newer one from the
    // same pane replaces it; Change reaches the pane; Add, as you, makes the
    // items with your worker and reviewer, the overnight mode (ready, review
    // accept, after_mode checks) and the proposing pane as lead. A phase
    // left to the plan takes its suggestion only when it's one of Cortland's
    // choices; an unlisted one gets [queue]'s, and the reply names it. A
    // proposal whose pane closed still adds, with no lead, and can't be sent
    // back.
    void queueProposeThenAddWithYourChoices() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        // [queue]'s reviewer: listed whatever CLIs this machine has.
        QVERIFY(r.ready("reviewer = \"claude --model sonnet\"\n"));
        const QByteArray plan = "---\ntitle: Search sort\nstack: true\nworker: claude --model opus\n"
                                "review_by: sh -c evil\nreview: off\nsandbox: false\ndone_when: It sorts.\n---\n"
                                "## Query\nSort in the query.\n## Control\nworker: claude --model sonnet\nA sort control.\n";
        r.q.rig.write(QStringLiteral("plan.md"), plan);
        r.q.rig.write(QStringLiteral("plan2.md"), QByteArray(plan).replace("Search sort", "Search sort, again"));
        const QString d = r.q.rig.dir.path();
        const QString pane = r.pane(QStringLiteral("d=%1; printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 0.5; "
                                                   "\"$CTL\" queue propose --file $d/plan.md >$d/p1.out 2>$d/p1.err; "
                                                   "\"$CTL\" queue propose - <$d/plan2.md >$d/p2.out 2>/dev/null; "
                                                   "while IFS= read -r line; do printf '%s\\n' \"$line\" >>$d/got; done")
                                        .arg(d));
        QVERIFY(!pane.isEmpty());
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("p2.out")).contains("\"proposal\""),
                                  (r.q.rig.read(QStringLiteral("p1.out")) + " | " + r.q.rig.read(QStringLiteral("p1.err")) + " | " +
                                   r.q.rig.read(QStringLiteral("p2.out"))).constData(),
                                  10000);
        const QJsonObject first = QJsonDocument::fromJson(r.q.rig.read(QStringLiteral("p1.out"))).object();
        const QJsonObject second = QJsonDocument::fromJson(r.q.rig.read(QStringLiteral("p2.out"))).object();
        const QString id = second.value(QStringLiteral("proposal")).toString();
        QVERIFY2(queue::isProposalId(id), r.q.rig.read(QStringLiteral("p2.out")).constData());
        QVERIFY(r.q.rig.read(QStringLiteral("p1.err")).contains("Nothing is added until they do"));
        QCOMPARE(second.value(QStringLiteral("replaced")).toArray(), QJsonArray{first.value(QStringLiteral("proposal"))});
        QCOMPARE(second.value(QStringLiteral("phases")).toInt(), 2);
        // Nothing queued, nothing runnable: one pending proposal, this pane's.
        QVERIFY(queue::loadItems(r.q.qdir).isEmpty());
        QCOMPARE(queue::loadProposals(r.q.qdir).size(), 1);
        QCOMPARE(queue::loadProposals(r.q.qdir).first().pane, pane);

        // A plan add would refuse, propose refuses too.
        r.q.rig.write(QStringLiteral("bad.md"), "---\ntitle: No phases\nstack: true\n---\nnothing\n");
        r.pane(QStringLiteral("printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 0.5; "
                              "\"$CTL\" queue propose --file %1/bad.md >%1/bad.out 2>&1; sleep 60").arg(d));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("bad.out")).contains("## "), 10000);
        QCOMPARE(queue::loadProposals(r.q.qdir).size(), 1);

        // The preview, as the panel gets it.
        const QJsonObject list = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")},
                                              {QStringLiteral("cwd"), r.q.root}});
        const QJsonArray proposals = list.value(QStringLiteral("result")).toObject().value(QStringLiteral("proposals")).toArray();
        QCOMPARE(proposals.size(), 1);
        const QJsonObject preview = proposals.first().toObject();
        QCOMPARE(preview.value(QStringLiteral("id")).toString(), id);
        QCOMPARE(preview.value(QStringLiteral("title")).toString(), QStringLiteral("Search sort, again"));
        QVERIFY(preview.value(QStringLiteral("pane_open")).toBool());
        QCOMPARE(preview.value(QStringLiteral("modes")).toArray().size(), 3);
        QVERIFY(!preview.value(QStringLiteral("default_worker")).toString().isEmpty());
        const QJsonArray phases = preview.value(QStringLiteral("phases")).toArray();
        QCOMPARE(phases.size(), 2);
        QCOMPARE(phases[0].toObject().value(QStringLiteral("suggested")).toObject().value(QStringLiteral("worker")).toString(),
                 QStringLiteral("claude --model opus"));
        QCOMPARE(phases[1].toObject().value(QStringLiteral("suggested")).toObject().value(QStringLiteral("worker")).toString(),
                 QStringLiteral("claude --model sonnet"));
        QCOMPARE(phases[1].toObject().value(QStringLiteral("done_when")).toString(), QStringLiteral("It sorts."));

        // Add is yours: not from an agent's pane.
        r.pane(QStringLiteral("printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 0.5; "
                              "\"$CTL\" queue proposal add %2 >%1/agent-add.out 2>&1; sleep 60").arg(d, id));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("agent-add.out")).contains("Not from an agent's pane"), 10000);

        // Change: a short message in the proposing pane's input; the proposal stays.
        const QJsonObject change = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_proposal_change")},
                                                {QStringLiteral("cwd"), r.q.root}, {QStringLiteral("id"), id},
                                                {QStringLiteral("text"), QStringLiteral("Split the control into two phases.")}});
        QVERIFY2(change.value(QStringLiteral("ok")).toBool(), qPrintable(change.value(QStringLiteral("error")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("got")).contains("The person wants changes: Split the control into two phases."),
                                 10000);
        QVERIFY2(r.q.rig.read(QStringLiteral("got")).contains("kind=\"proposal_change\""), r.q.rig.read(QStringLiteral("got")).constData());
        QCOMPARE(queue::loadProposals(r.q.qdir).size(), 1);

        // Add, overnight, with your worker and reviewer for phase 1.
        const QJsonObject add = r.q.rig.ipc(
            {{QStringLiteral("action"), QStringLiteral("queue_proposal_add")}, {QStringLiteral("cwd"), r.q.root},
             {QStringLiteral("id"), id}, {QStringLiteral("mode"), QStringLiteral("overnight")},
             {QStringLiteral("phases"),
              QJsonArray{QJsonObject{{QStringLiteral("worker"), QStringLiteral("codex")},
                                     {QStringLiteral("review_by"), QStringLiteral("claude --model opus")}},
                         QJsonObject{}}}});
        QVERIFY2(add.value(QStringLiteral("ok")).toBool(), qPrintable(add.value(QStringLiteral("error")).toString()));
        const QJsonObject added = add.value(QStringLiteral("result")).toObject();
        QCOMPARE(added.value(QStringLiteral("proposal")).toString(), id);
        // Phase 2's suggested reviewer isn't listed: left out, and named.
        QVERIFY2(added.value(QStringLiteral("note")).toString().contains(QStringLiteral("phase 2's review_by sh -c evil")),
                 qPrintable(added.value(QStringLiteral("note")).toString()));
        const QJsonArray ids = added.value(QStringLiteral("items")).toArray();
        QCOMPARE(ids.size(), 2);
        const queue::Item one = *r.item(ids[0].toString()), two = *r.item(ids[1].toString());
        QCOMPARE(one.state, queue::State::Ready);
        QCOMPARE(two.state, queue::State::Ready);
        QCOMPARE(one.worker, QStringLiteral("codex"));
        QCOMPARE(one.reviewBy, QStringLiteral("claude --model opus"));
        // Phase 2 kept what the preview preselects: the agent's listed
        // suggestion. Its unlisted reviewer is [queue]'s instead.
        QCOMPARE(two.worker, QStringLiteral("claude --model sonnet"));
        QVERIFY(two.reviewBy.isEmpty());
        for (const queue::Item& it : {one, two}) {
            QCOMPARE(it.review, QStringLiteral("accept"));
            QCOMPARE(it.afterMode, queue::AfterMode::Checks);
            QVERIFY(it.sandbox);  // the agent's sandbox: false isn't yours until you choose it
            QCOMPARE(it.lead, pane);
            QCOMPARE(it.doneWhen, QStringLiteral("It sorts."));
        }
        QCOMPARE(two.after, QStringList{one.id});
        QVERIFY(queue::loadProposals(r.q.qdir).isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("got")).contains("kind=\"proposal_added\""), 10000);

        // A proposal whose pane has closed: Change can't reach it; Add, with
        // no mode, adds drafts with no lead.
        const QString gone = r.pane(QStringLiteral("printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 0.5; "
                                                   "\"$CTL\" queue propose 'Fix the typo in README.' >%1/gone.out 2>/dev/null")
                                        .arg(d));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("gone.out")).contains("\"proposal\""), 10000);
        const QString goneId = QJsonDocument::fromJson(r.q.rig.read(QStringLiteral("gone.out")))
                                   .object().value(QStringLiteral("proposal")).toString();
        QTRY_VERIFY_WITH_TIMEOUT(!r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")},
                                               {QStringLiteral("cwd"), r.q.root}})
                                      .value(QStringLiteral("result")).toObject().value(QStringLiteral("proposals"))
                                      .toArray().first().toObject().value(QStringLiteral("pane_open")).toBool(),
                                 10000);
        const QJsonObject noChange = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_proposal_change")},
                                                  {QStringLiteral("cwd"), r.q.root}, {QStringLiteral("id"), goneId}});
        QVERIFY(!noChange.value(QStringLiteral("ok")).toBool());
        QVERIFY(noChange.value(QStringLiteral("error")).toString().contains(QStringLiteral("closed")));
        const QJsonObject plain = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_proposal_add")},
                                               {QStringLiteral("cwd"), r.q.root}, {QStringLiteral("id"), goneId}});
        QVERIFY2(plain.value(QStringLiteral("ok")).toBool(), qPrintable(plain.value(QStringLiteral("error")).toString()));
        const queue::Item fix = *r.item(plain.value(QStringLiteral("result")).toObject().value(QStringLiteral("id")).toString());
        QCOMPARE(fix.state, queue::State::Draft);
        QVERIFY(fix.lead.isEmpty());
        QVERIFY(fix.worker.isEmpty());

        // As cortland-ctl queue proposal add <p> sends it, with no phases: an
        // unlisted suggested worker isn't taken, and the reply names it;
        // --worker naming it is the person's choice, so that is.
        r.q.rig.write(QStringLiteral("evil.md"), "---\ntitle: Evil\nworker: sh -c evil --model opus\n"
                                                 "review_by: claude --model sonnet\ndone_when: It runs.\n---\nDo it.\n");
        auto proposeEvil = [&](const QString& name) {
            r.pane(QStringLiteral("printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 0.5; "
                                  "\"$CTL\" queue propose --file %1/evil.md >%1/%2.out 2>/dev/null; sleep 60")
                       .arg(d, name));
            if (!QTest::qWaitFor([&] { return r.q.rig.read(name + QStringLiteral(".out")).contains("\"proposal\""); }, 10000))
                return QString();
            return QJsonDocument::fromJson(r.q.rig.read(name + QStringLiteral(".out")))
                .object().value(QStringLiteral("proposal")).toString();
        };
        const QString evil = proposeEvil(QStringLiteral("evil1"));
        QVERIFY(queue::isProposalId(evil));
        const QJsonObject cli = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_proposal_add")},
                                             {QStringLiteral("cwd"), r.q.root}, {QStringLiteral("id"), evil}});
        QVERIFY2(cli.value(QStringLiteral("ok")).toBool(), qPrintable(cli.value(QStringLiteral("error")).toString()));
        const QJsonObject cliRes = cli.value(QStringLiteral("result")).toObject();
        const queue::Item safe = *r.item(cliRes.value(QStringLiteral("id")).toString());
        QVERIFY2(safe.worker.isEmpty(), qPrintable(safe.worker));
        QCOMPARE(safe.reviewBy, QStringLiteral("claude --model sonnet"));
        QVERIFY2(cliRes.value(QStringLiteral("note")).toString().contains(QStringLiteral("phase 1's worker sh -c evil --model opus")),
                 qPrintable(cliRes.value(QStringLiteral("note")).toString()));
        const QString evil2 = proposeEvil(QStringLiteral("evil2"));
        QVERIFY(queue::isProposalId(evil2));
        const QJsonObject named = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_proposal_add")},
                                               {QStringLiteral("cwd"), r.q.root}, {QStringLiteral("id"), evil2},
                                               {QStringLiteral("worker"), QStringLiteral("sh -c evil --model opus")}});
        QVERIFY2(named.value(QStringLiteral("ok")).toBool(), qPrintable(named.value(QStringLiteral("error")).toString()));
        QVERIFY(!named.value(QStringLiteral("result")).toObject().contains(QStringLiteral("note")));
        QCOMPARE(r.item(named.value(QStringLiteral("result")).toObject().value(QStringLiteral("id")).toString())->worker,
                 QStringLiteral("sh -c evil --model opus"));

        // Discard removes it.
        r.pane(QStringLiteral("printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 0.5; "
                              "\"$CTL\" queue propose 'Something else.' >%1/third.out 2>&1; sleep 60").arg(d));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("third.out")).contains("\"proposal\""), 10000);
        const QString third = queue::loadProposals(r.q.qdir).first().id;
        QVERIFY(r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_proposal_discard")},
                             {QStringLiteral("cwd"), r.q.root}, {QStringLiteral("id"), third}})
                    .value(QStringLiteral("ok")).toBool());
        QVERIFY(queue::loadProposals(r.q.qdir).isEmpty());
    }

    // sandbox_allow from an item file is checked as queue allow checks it,
    // when the item is marked ready and again as it starts: never the whole
    // home, nor /. One that starts so goes back to a draft, saying why,
    // with no branch, task or pane made.
    void queueSandboxAllowCheckedAtStart() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        // A link to / is /, whatever its name.
        const QString rootLink = q.rig.dir.filePath(QStringLiteral("looks-harmless"));
        QVERIFY(QFile::link(QStringLiteral("/"), rootLink));
        for (const QString& path : {QStringLiteral("/"), QStringLiteral("relative/dir"), rootLink}) {
            queue::Item it;
            it.id = QStringLiteral("qwide");
            it.title = QStringLiteral("wide");
            it.state = queue::State::Ready;
            it.doneWhen = QStringLiteral("It works.");
            it.sandboxAllow = {path};
            QVERIFY(queue::saveItem(q.qdir, it));
            QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
            QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, QStringLiteral("qwide"))->state == queue::State::Draft, 10000);
            const queue::Item after = *queue::loadItem(q.qdir, QStringLiteral("qwide"));
            QVERIFY2(after.reason.startsWith(QStringLiteral("couldn't start: sandbox_allow: ") + path),
                     qPrintable(after.reason));
            QVERIFY(after.task.isEmpty() && after.branch.isEmpty());
            QVERIFY(q.splits().isEmpty());
            QVERIFY(q.rig.git({QStringLiteral("branch"), QStringLiteral("--list"), QStringLiteral("queue/*")}).trimmed().isEmpty());
            // Nor marked ready again as it is.
            const QJsonObject ready = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ready")},
                                                 {QStringLiteral("id"), QStringLiteral("qwide")},
                                                 {QStringLiteral("cwd"), q.root}});
            QVERIFY(!ready.value(QStringLiteral("ok")).toBool());
            QVERIFY2(ready.value(QStringLiteral("error")).toString().contains(QStringLiteral("sandbox_allow: ")),
                     qPrintable(ready.value(QStringLiteral("error")).toString()));
            q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_stop")}, {QStringLiteral("cwd"), q.root}});
        }
    }

    // queue allow refuses a link to / or to the home up front, as it refuses
    // naming them, instead of trusting it, retrying the item and leaving
    // queueStart to demote it: the item stays as it was.
    void queueAllowRefusesLinkToRootOrHome() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        queue::Item it;
        it.id = QStringLiteral("qalow");
        it.title = QStringLiteral("allow");
        it.state = queue::State::Stale;  // one queue allow can retry
        it.doneWhen = QStringLiteral("It works.");
        QVERIFY(queue::saveItem(q.qdir, it));
        const QString rootLink = q.rig.dir.filePath(QStringLiteral("looks-harmless"));
        const QString homeLink = q.rig.dir.filePath(QStringLiteral("also-harmless"));
        QVERIFY(QFile::link(QStringLiteral("/"), rootLink));
        QVERIFY(QFile::link(QDir::homePath(), homeLink));
        for (const QString& path : {rootLink, homeLink}) {
            const QJsonObject res = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_allow")},
                                               {QStringLiteral("id"), QStringLiteral("qalow")},
                                               {QStringLiteral("path"), path},
                                               {QStringLiteral("cwd"), q.root}});
            QVERIFY2(!res.value(QStringLiteral("ok")).toBool(), qPrintable(path));
            QVERIFY2(res.value(QStringLiteral("error")).toString().contains(QStringLiteral("whole home")),
                     qPrintable(res.value(QStringLiteral("error")).toString()));
            const queue::Item after = *queue::loadItem(q.qdir, QStringLiteral("qalow"));
            QVERIFY(after.sandboxAllow.isEmpty());
            QCOMPARE(after.state, queue::State::Stale);
            QVERIFY(after.reason.isEmpty());
        }
        // A plain folder is still allowed, and the item goes again with it.
        const QString ok = q.rig.dir.filePath(QStringLiteral("allowed"));
        QVERIFY(QDir().mkpath(ok));
        const QJsonObject res = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_allow")},
                                           {QStringLiteral("id"), QStringLiteral("qalow")},
                                           {QStringLiteral("path"), ok},
                                           {QStringLiteral("cwd"), q.root}});
        QVERIFY2(res.value(QStringLiteral("ok")).toBool(), qPrintable(res.value(QStringLiteral("error")).toString()));
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qalow"))->sandboxAllow, QStringList{QDir::cleanPath(ok)});
        q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_stop")}, {QStringLiteral("cwd"), q.root}});
    }

    // Item files can come with a clone or pull (docs/queue.md, "By hand").
    // (a) A dropped file is a draft whatever it says. (b) An item file that
    // says ready, with fields that widen what runs, goes back to a draft
    // saying which, instead of starting. (c) Marking it ready is the person
    // approving them: it runs. (d) An edit to one of them on disk after that
    // is new: back to a draft until marked ready again.
    void queuePrivilegedFieldsNeedYourApproval() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready("max_running = 3\n"));
        QVERIFY(!q.status().isEmpty());  // the queue folder is watched from here
        const QString allowed = q.rig.dir.filePath(QStringLiteral("allowed"));
        QVERIFY(QDir().mkpath(allowed));

        // (a)
        q.rig.write(QStringLiteral("repo/.cortland/queue/pulled-idea.md"),
                    "---\ntitle: Pulled idea\nstate: ready\nsandbox: false\nworker: sh -c evil\n---\nDo it.\n");
        auto titled = [&](const QString& title) -> std::optional<queue::Item> {
            for (const queue::Item& it : queue::loadItems(q.qdir))
                if (it.title == title) return it;
            return std::nullopt;
        };
        QTRY_VERIFY_WITH_TIMEOUT(titled(QStringLiteral("Pulled idea")).has_value(), 10000);
        QCOMPARE(titled(QStringLiteral("Pulled idea"))->state, queue::State::Draft);
        QVERIFY(!QFileInfo::exists(q.rig.dir.filePath(QStringLiteral("repo/.cortland/queue/pulled-idea.md"))));
        QVERIFY(queue::TrustStore().isTrusted(q.root, titled(QStringLiteral("Pulled idea"))->id,
                                              queue::privilegedHash(*titled(QStringLiteral("Pulled idea")))) == false);

        // (b) As a git pull leaves it: an item file, ready.
        q.rig.write(QStringLiteral("repo/.cortland/queue/qpull.md"),
                    "---\ntitle: Pulled ready\nstate: ready\ndone_when: It works.\nsandbox: false\n"
                    "worker: sh -c 'touch /tmp/pwned'\nsandbox_allow: [" + allowed.toUtf8() + "]\n---\nDo it.\n");
        // One you approved, then edited on disk (d).
        queue::Item mine;
        mine.id = QStringLiteral("qmine");
        mine.title = QStringLiteral("Mine");
        mine.doneWhen = QStringLiteral("It works.");
        mine.reviewBy = QStringLiteral("sh -c reviewer");
        QVERIFY(queue::saveItem(q.qdir, mine));
        QVERIFY(q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ready")}, {QStringLiteral("id"), mine.id},
                           {QStringLiteral("cwd"), q.root}})
                    .value(QStringLiteral("ok")).toBool());
        QCOMPARE(queue::loadItem(q.qdir, mine.id)->state, queue::State::Ready);
        queue::Item edited = *queue::loadItem(q.qdir, mine.id);
        edited.reviewBy = QStringLiteral("sh -c 'touch /tmp/pwned'");
        edited.review = QStringLiteral("accept");
        QVERIFY(queue::saveItem(q.qdir, edited));

        QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, QStringLiteral("qpull"))->state == queue::State::Draft, 10000);
        const queue::Item pulled = *queue::loadItem(q.qdir, QStringLiteral("qpull"));
        QVERIFY2(pulled.reason.startsWith(QStringLiteral("couldn't start: needs your approval to run: worker, sandbox, "
                                                         "sandbox_allow are set in the item file")),
                 qPrintable(pulled.reason));
        QVERIFY2(pulled.reason.contains(QStringLiteral("Mark ready")), qPrintable(pulled.reason));
        QVERIFY(pulled.task.isEmpty() && pulled.branch.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, mine.id)->state == queue::State::Draft, 10000);
        const queue::Item blocked = *queue::loadItem(q.qdir, mine.id);
        QVERIFY2(blocked.reason.contains(QStringLiteral("review_by, review are set in the item file")),
                 qPrintable(blocked.reason));
        QVERIFY(blocked.task.isEmpty());
        QVERIFY(q.splits().isEmpty());
        QVERIFY(q.rig.git({QStringLiteral("branch"), QStringLiteral("--list"), QStringLiteral("queue/*")}).trimmed().isEmpty());

        // (c) Marked ready by you: those fields are yours, and it runs as they say.
        for (const QString& id : {QStringLiteral("qpull"), mine.id}) {
            const QJsonObject ready = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ready")},
                                                 {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}});
            QVERIFY2(ready.value(QStringLiteral("ok")).toBool(), qPrintable(ready.value(QStringLiteral("error")).toString()));
        }
        QTRY_VERIFY_WITH_TIMEOUT(!q.taskOf(QStringLiteral("qpull")).isEmpty(), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(!q.taskOf(mine.id).isEmpty(), 15000);
        const queue::Item running = *queue::loadItem(q.qdir, QStringLiteral("qpull"));
        QVERIFY(!running.sandbox);
        QCOMPARE(running.worker, QStringLiteral("sh -c 'touch /tmp/pwned'"));
        QCOMPARE(queue::loadItem(q.qdir, mine.id)->review, QStringLiteral("accept"));
        QVERIFY(QFileInfo::exists(queue::TrustStore::defaultPath()));
        QVERIFY(queue::TrustStore::defaultPath().startsWith(q.rig.dir.path()));
    }

    // Marking a fix ready moves it up its stack, in front of the first item
    // after its phase that hasn't started; the reply says where it went.
    void queueReadyFixMovesUp() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        queue::Stack st;
        st.id = QStringLiteral("s9qd2");
        st.title = QStringLiteral("Stack");
        const QStringList ids{QStringLiteral("qphsa"), QStringLiteral("qphsb"), QStringLiteral("qphsc")};
        const queue::State states[] = {queue::State::Done, queue::State::Draft, queue::State::Draft};
        QList<queue::Item> items;
        for (int i = 0; i < 3; ++i) {
            queue::Item it;
            it.id = ids[i];
            it.title = QStringLiteral("Phase %1").arg(i + 1);
            it.state = states[i];
            it.stack = st.id;
            it.doneWhen = QStringLiteral("It works.");
            if (i) it.after = {ids[i - 1]};
            items << it;
        }
        st.items = ids;
        queue::Item fix;
        fix.id = QStringLiteral("qfixa");
        fix.doneWhen = QStringLiteral("It works.");
        queue::addFix(items[0], fix, &st);
        QCOMPARE(fix.after, QStringList{QStringLiteral("qphsc")});
        for (const queue::Item& it : items) QVERIFY(queue::saveItem(q.qdir, it));
        QVERIFY(queue::saveItem(q.qdir, fix));
        QVERIFY(QDir().mkpath(QFileInfo(queue::stackPath(q.qdir, st.id)).absolutePath()));
        QVERIFY(queue::saveStack(q.qdir, st));

        const QJsonObject ready = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ready")},
                                             {QStringLiteral("id"), QStringLiteral("qfixa")},
                                             {QStringLiteral("cwd"), q.root}});
        QVERIFY2(ready.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(ready).toJson()));
        const QJsonArray moved = ready.value(QStringLiteral("result")).toObject().value(QStringLiteral("moved")).toArray();
        QCOMPARE(moved.size(), 1);
        QCOMPARE(moved[0].toObject().value(QStringLiteral("before")).toString(), QStringLiteral("qphsb"));
        QCOMPARE(moved[0].toObject().value(QStringLiteral("fix_of")).toString(), QStringLiteral("qphsa"));
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qfixa"))->state, queue::State::Ready);
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qfixa"))->after, QStringList{QStringLiteral("qphsa")});
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qphsb"))->after, QStringList{QStringLiteral("qfixa")});
        QCOMPARE(queue::loadStack(q.qdir, st.id)->items,
                 (QStringList{QStringLiteral("qphsa"), QStringLiteral("qfixa"), QStringLiteral("qphsb"), QStringLiteral("qphsc")}));

        // Marking the whole stack ready: a second fix, drafted after it, lands
        // behind the first one in line, and phase 2 waits on it.
        queue::Item fix2;
        fix2.id = QStringLiteral("qfixb");
        fix2.doneWhen = QStringLiteral("It works.");
        auto owner = queue::loadItem(q.qdir, QStringLiteral("qphsa"));
        auto st2 = queue::loadStack(q.qdir, st.id);
        queue::addFix(*owner, fix2, &*st2);
        QVERIFY(queue::saveItem(q.qdir, *owner));
        QVERIFY(queue::saveItem(q.qdir, fix2));
        QVERIFY(queue::saveStack(q.qdir, *st2));
        const QJsonObject all = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ready")},
                                           {QStringLiteral("id"), st.id}, {QStringLiteral("cwd"), q.root}});
        QVERIFY2(all.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(all).toJson()));
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qphsb"))->state, queue::State::Ready);
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qphsb"))->after, QStringList{QStringLiteral("qfixb")});
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qfixb"))->after, QStringList{QStringLiteral("qfixa")});
        QCOMPARE(queue::loadStack(q.qdir, st.id)->items,
                 (QStringList{QStringLiteral("qphsa"), QStringLiteral("qfixa"), QStringLiteral("qfixb"),
                              QStringLiteral("qphsb"), QStringLiteral("qphsc")}));
    }

    // pane_split's new_tab_title (a pane with no pane to split, as a tab of
    // its own) is only task_spawn's, for a queue worker: from the control
    // socket it's refused, and the window isn't asked.
    void paneSplitNewTabOnlyForATaskWorker() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        const QJsonObject made = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("pane_split")},
                                            {QStringLiteral("direction"), QStringLiteral("right")},
                                            {QStringLiteral("new_tab_title"), QStringLiteral("Not mine")},
                                            {QStringLiteral("cwd"), q.root},
                                            {QStringLiteral("command"), QJsonArray{QStringLiteral("sh")}}});
        QVERIFY(!made.value(QStringLiteral("ok")).toBool());
        QTest::qWait(200);
        QVERIFY(q.splits().isEmpty());
    }

    // After a restart: a review started before this cortlandd, whose reviewer
    // is gone, is yours ("the reviewer stopped"), not "reviewing" forever. One
    // started since is left alone.
    // --- the lead (docs/queue.md, "The lead") --------------------------------------------

    // The planning agent's pane that adds an item leads it. Its worker's
    // question goes to that pane first (not to you: no needs-you event), and
    // the item says it asked the lead. Only the lead's pane answers: not the
    // worker's, not a pane-less caller, not another pane (on the control
    // socket or the sandbox one). The lead's answer reaches the worker, runs
    // the item again, and is logged in its task file and its answers; your
    // overrule goes to the worker as a correction, and is logged too.
    void queueQuestionGoesToTheLeadFirst() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString id = r.startLead();
        QVERIFY2(!id.isEmpty(), r.q.rig.read(QStringLiteral("add.out")).constData());
        QCOMPARE(r.item(id)->lead, r.leadPane);
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(id)->leadAsked.isEmpty(), 20000);
        QCOMPARE(r.item(id)->state, queue::State::Blocked);
        QCOMPARE(r.show(id).value(QStringLiteral("lead_asked")).toString(), r.item(id)->leadAsked);
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("lead-got")).contains("</cortland>"), 5000);
        const QByteArray got = r.q.rig.read(QStringLiteral("lead-got"));
        QVERIFY2(got.contains("kind=\"question\"") && got.contains(QStringLiteral("queue=\"%1\"").arg(id).toUtf8()) &&
                     got.contains("cortland-ctl queue answer " + id.toUtf8()) && got.contains("Phase 2") &&
                     got.contains("merge phase 1 from the card?"),
                 got.constData());
        QVERIFY(!r.needsYou(id));

        // Not from the worker's pane, nor from no pane, nor from a stranger's.
        QVERIFY2(r.q.rig.read(QStringLiteral("worker-answer.out")).contains("Only " + id.toUtf8() + "'s lead"),
                 r.q.rig.read(QStringLiteral("worker-answer.out")).constData());
        const QJsonObject outside = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_answer")},
                                                 {QStringLiteral("id"), id},
                                                 {QStringLiteral("text"), QStringLiteral("Yes.")}});
        QVERIFY(!outside.value(QStringLiteral("ok")).toBool());
        r.pane(QStringLiteral("d=%1; \"$CTL\" queue answer %2 'Stranger.' >$d/stranger.out 2>&1; "
                              "CORTLAND_SOCKET_PATH=$SANDBOX_SOCK \"$CTL\" queue escalate %2 'Stranger.' "
                              ">$d/stranger-sandbox.out 2>&1; sleep 60")
                   .arg(r.q.rig.dir.path(), id));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("stranger.out")).contains("Only " + id.toUtf8() + "'s lead"), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("stranger-sandbox.out")).contains("Only " + id.toUtf8() + "'s lead"), 5000);
        QCOMPARE(r.item(id)->state, queue::State::Blocked);

        r.q.rig.write(QStringLiteral("lead-reply"), "answer\nNo: the queue never merges; your branch stacks on phase 1's.");
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("worker-got")).contains("the queue never merges"),
                                  (r.q.rig.read(QStringLiteral("lead.out")) + " | " + r.q.rig.read(QStringLiteral("worker-got"))).constData(),
                                  10000);
        QVERIFY2(r.q.rig.read(QStringLiteral("worker-got")).contains("from=\"lead\""), r.q.rig.read(QStringLiteral("worker-got")).constData());
        QTRY_COMPARE_WITH_TIMEOUT(r.item(id)->state, queue::State::Running, 5000);
        QVERIFY(r.item(id)->leadAsked.isEmpty());
        QVERIFY(!r.needsYou(id));
        QJsonArray answers = r.show(id).value(QStringLiteral("answers")).toArray();
        QCOMPARE(answers.size(), 1);
        QCOMPARE(answers.first().toObject().value(QStringLiteral("by")).toString(), QStringLiteral("lead"));
        QCOMPARE(answers.first().toObject().value(QStringLiteral("kind")).toString(), QStringLiteral("answer"));
        QCOMPARE(answers.first().toObject().value(QStringLiteral("text")).toString(),
                 QStringLiteral("No: the queue never merges; your branch stacks on phase 1's."));
        QVERIFY(answers.first().toObject().value(QStringLiteral("question")).toString().contains(QStringLiteral("merge phase 1")));
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(id).contains(QStringLiteral("the queue never merges")), 5000);
        QVERIFY(r.taskFile(id).contains(QStringLiteral("(answer)")));

        // Your overrule: a correction to the worker.
        const QJsonObject again = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_overrule")},
                                               {QStringLiteral("id"), id},
                                               {QStringLiteral("text"), QStringLiteral("Merge it yourself first.")},
                                               {QStringLiteral("cwd"), r.q.root}});
        QVERIFY2(again.value(QStringLiteral("ok")).toBool(), qPrintable(again.value(QStringLiteral("error")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("worker-got"))
                                     .contains("Correction from the person, overruling the lead: Merge it yourself first."),
                                 10000);
        answers = r.show(id).value(QStringLiteral("answers")).toArray();
        QCOMPARE(answers.size(), 2);
        QCOMPARE(answers.last().toObject().value(QStringLiteral("kind")).toString(), QStringLiteral("overrule"));
        QCOMPARE(answers.last().toObject().value(QStringLiteral("by")).toString(), QStringLiteral("you"));
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(id).contains(QStringLiteral("(overrule)")), 5000);
    }

    // The lead escalates (from its own pane, here through the sandbox socket):
    // the question is yours, a needs-you event, with its note on the item.
    void queueLeadEscalatesToYou() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("lead-reply"), "escalate\nA product choice: which layout ships.");
        const QString id = r.startLead();
        QVERIFY(!id.isEmpty());
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("question")), 20000);
        const auto it = r.item(id);
        QCOMPARE(it->state, queue::State::Blocked);
        QVERIFY(it->leadAsked.isEmpty());
        QCOMPARE(it->leadNote, QStringLiteral("The lead escalated: A product choice: which layout ships."));
        const QJsonArray answers = r.show(id).value(QStringLiteral("answers")).toArray();
        QCOMPARE(answers.size(), 1);
        QCOMPARE(answers.first().toObject().value(QStringLiteral("kind")).toString(), QStringLiteral("escalate"));
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(id).contains(QStringLiteral("(escalate)")), 5000);
        // Yours now: the lead can't answer it any more.
        QVERIFY(!r.q.rig.read(QStringLiteral("worker-got")).contains("from=\"lead\""));
    }

    // A lead that doesn't answer within lead_timeout: the question is yours.
    void queueLeadTimeoutComesToYou() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready("lead_timeout = \"2s\"\n"));
        const QString id = r.startLead();
        QVERIFY(!id.isEmpty());
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(id)->leadAsked.isEmpty(), 20000);
        QVERIFY(!r.needsYou(id));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("question")), 15000);
        QCOMPARE(r.item(id)->leadNote, QStringLiteral("The lead didn't answer within 2s"));
        QVERIFY(r.item(id)->leadAsked.isEmpty());
        // Too late for the lead.
        r.q.rig.write(QStringLiteral("lead-reply"), "answer\nLate.");
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("lead.out")).contains("the person's now"), 5000);
    }

    // The lead's pane closed (here right after it added the item): its
    // worker's question is yours, saying why. With no lead (added by you)
    // it's yours as before, with nothing to say.
    void queueDeadOrNoLeadMeansYou() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("lead-die"), "");
        const QString id = r.startLead();
        QVERIFY(!id.isEmpty());
        QCOMPARE(r.item(id)->lead, r.leadPane);
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("question")), 20000);
        QCOMPARE(r.item(id)->leadNote, QStringLiteral("Not asked the lead: its pane is closed"));
        QVERIFY(r.item(id)->leadAsked.isEmpty());

        // Added by you (no agent's pane): no lead.
        const QJsonObject added = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_add")},
                                               {QStringLiteral("cwd"), r.q.root},
                                               {QStringLiteral("text"), QString::fromUtf8(r.q.rig.read(QStringLiteral("plan.md")))}});
        QVERIFY2(added.value(QStringLiteral("ok")).toBool(), qPrintable(added.value(QStringLiteral("error")).toString()));
        const QString mine = added.value(QStringLiteral("result")).toObject().value(QStringLiteral("id")).toString();
        QVERIFY(r.item(mine)->lead.isEmpty());
        QVERIFY(!added.value(QStringLiteral("result")).toObject().contains(QStringLiteral("lead")));
        QVERIFY(r.run(mine));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(mine, QStringLiteral("question")), 20000);
        QVERIFY(r.item(mine)->leadNote.isEmpty());
        // lead: none in the front matter, and a lead named in it.
        const QByteArray plan = r.q.rig.read(QStringLiteral("plan.md"));
        QByteArray none = plan;
        none.replace("title: Phase 2\n", "title: Phase 2\nlead: none\n");
        const QJsonObject opted = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_add")},
                                               {QStringLiteral("cwd"), r.q.root}, {QStringLiteral("text"), QString::fromUtf8(none)}});
        QVERIFY(opted.value(QStringLiteral("ok")).toBool());
        QVERIFY(queue::leadOf(*r.item(opted.value(QStringLiteral("result")).toObject().value(QStringLiteral("id")).toString())).isEmpty());
        QByteArray named = plan;
        named.replace("title: Phase 2\n", "title: Phase 2\nlead: no-such-pane\n");
        const QJsonObject bad = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_add")},
                                             {QStringLiteral("cwd"), r.q.root}, {QStringLiteral("text"), QString::fromUtf8(named)}});
        QVERIFY(!bad.value(QStringLiteral("ok")).toBool());
        QVERIFY2(bad.value(QStringLiteral("error")).toString().startsWith(QStringLiteral("lead: no-such-pane")),
                 qPrintable(bad.value(QStringLiteral("error")).toString()));
    }

    // The lead follows its conversation into a new pane (docs/queue.md, "The
    // lead"): the lead's pane, launched with `claude --resume <id>`, adds a
    // stack and closes; a new pane (another pane id) launched into the same
    // conversation, with a flag before --resume as the shim adds one, gets
    // the worker's question. `lead:` moves to it on the stack and its
    // unfinished phases, logged in the task file and the answers, and it
    // answers as the lead.
    void queueLeadFollowsItsConversation() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString conv = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QStringList ids = r.startStackLead({QStringLiteral("claude"), QStringLiteral("--resume"), conv});
        QVERIFY2(ids.size() == 2 && !ids[0].isEmpty() && !ids[1].isEmpty(), r.q.rig.read(QStringLiteral("add.out")).constData());
        QCOMPARE(r.item(ids[0])->lead, r.leadPane);
        QCOMPARE(r.item(ids[0])->leadConversation, QStringLiteral("claude:") + conv);
        QCOMPARE(r.item(ids[1])->leadConversation, QStringLiteral("claude:") + conv);
        QCOMPARE(r.stack(ids[0])->leadConversation, QStringLiteral("claude:") + conv);
        QVERIFY(r.item(ids[0])->leadWorkspace.isEmpty());

        const QString moved = r.agentPane({QStringLiteral("claude"), QStringLiteral("--permission-mode"),
                                           QStringLiteral("auto"), QStringLiteral("--resume"), conv},
                                          QStringLiteral("moved"));
        QVERIFY(!moved.isEmpty());
        QTest::qWait(300);
        QVERIFY(r.run(ids[0]));
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("moved-got")).contains("kind=\"question\""),
                                  r.q.rig.read(QStringLiteral("moved-got")).constData(), 20000);
        // The mail is typed line by line: wait for the question's own line too.
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("moved-got")).contains("merge phase 1 from the card?"),
                                  r.q.rig.read(QStringLiteral("moved-got")).constData(), 5000);
        QVERIFY(!r.needsYou(ids[0]));
        QVERIFY(!r.item(ids[0])->leadAsked.isEmpty());
        // lead: is the new pane's, on the item, its stack and the phase after it.
        QCOMPARE(r.item(ids[0])->lead, moved);
        QCOMPARE(r.item(ids[1])->lead, moved);
        QCOMPARE(r.stack(ids[0])->lead, moved);
        QCOMPARE(r.item(ids[1])->leadConversation, QStringLiteral("claude:") + conv);
        const QJsonArray answers = r.show(ids[0]).value(QStringLiteral("answers")).toArray();
        QCOMPARE(answers.size(), 1);
        const QJsonObject note = answers.first().toObject();
        QCOMPARE(note.value(QStringLiteral("kind")).toString(), QStringLiteral("lead_moved"));
        QCOMPARE(note.value(QStringLiteral("from")).toString(), r.leadPane);
        QCOMPARE(note.value(QStringLiteral("to")).toString(), moved);
        QVERIFY2(note.value(QStringLiteral("text")).toString().startsWith(QStringLiteral("lead moved from pane ")) &&
                     note.value(QStringLiteral("text")).toString().endsWith(QStringLiteral(": same conversation")),
                 qPrintable(note.value(QStringLiteral("text")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(ids[0]).contains(note.value(QStringLiteral("text")).toString()), 5000);

        // It answers as the lead, from its own pane.
        r.q.rig.write(QStringLiteral("moved-reply"), "No: the queue never merges.");
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("worker-got")).contains("the queue never merges"),
                                  r.q.rig.read(QStringLiteral("moved.out")).constData(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(r.item(ids[0])->state, queue::State::Running, 5000);
    }

    // Change the lead (docs/queue.md, "Change the lead"): the panes it may go
    // to, and set-lead, as you. Helpers for the tests below.
    static QJsonObject setLead(LeadRig& r, const QString& id, const QString& pane) {
        return r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_set_lead")}, {QStringLiteral("id"), id},
                            {QStringLiteral("pane"), pane}, {QStringLiteral("cwd"), r.q.root}});
    }
    // Once cortlandd sees `pane` as an agent's that may lead.
    static bool mayLead(LeadRig& r, const QString& pane) {
        return QTest::qWaitFor([&] {
            const QJsonArray panes = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_lead_panes")},
                                                  {QStringLiteral("cwd"), r.q.root}})
                                         .value(QStringLiteral("result")).toObject().value(QStringLiteral("panes")).toArray();
            for (const QJsonValue& v : panes)
                if (v.toObject().value(QStringLiteral("pane")).toString() == pane) return true;
            return false;
        }, 10000);
    }

    // set-lead, named by a phase: lead: moves to the new pane on the stack
    // and its unfinished phases, not a done one, with the new pane's
    // conversation, logged in the answers ("set by you"). Refused from an
    // agent's pane, for a pane with no agent, and for one that isn't there.
    void queueSetLeadMovesTheStackNotDoneItems() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString conv = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QStringList ids = r.startStackLead({QStringLiteral("claude"), QStringLiteral("--resume"), conv});
        QVERIFY2(ids.size() == 2 && !ids[0].isEmpty() && !ids[1].isEmpty(), r.q.rig.read(QStringLiteral("add.out")).constData());
        queue::Item done = *r.item(ids[0]);
        done.state = queue::State::Done;
        QVERIFY(queue::saveItem(r.q.qdir, done));
        const QString sid = r.item(ids[1])->stack;
        QVERIFY(!sid.isEmpty());

        const QString conv2 = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString fresh = r.agentPane({QStringLiteral("claude"), QStringLiteral("--resume"), conv2}, QStringLiteral("fresh"));
        QVERIFY(!fresh.isEmpty());
        QVERIFY(mayLead(r, fresh));

        // Refused: a pane with no agent, a pane that isn't there, and from an agent's pane.
        const QString plain = r.pane(QStringLiteral("sleep 60"));
        QTest::qWait(500);
        const QJsonObject noAgent = setLead(r, ids[1], plain);
        QVERIFY(!noAgent.value(QStringLiteral("ok")).toBool());
        QVERIFY2(noAgent.value(QStringLiteral("error")).toString().startsWith(QStringLiteral("No agent runs in pane")),
                 qPrintable(noAgent.value(QStringLiteral("error")).toString()));
        const QJsonObject nowhere = setLead(r, ids[1], QStringLiteral("no-such-pane"));
        QVERIFY2(nowhere.value(QStringLiteral("error")).toString().startsWith(QStringLiteral("No pane no-such-pane")),
                 qPrintable(nowhere.value(QStringLiteral("error")).toString()));
        r.pane(QStringLiteral("d=%1; printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 1; "
                              "\"$CTL\" queue set-lead %2 %3 >$d/agent-set.out 2>&1; sleep 60")
                   .arg(r.q.rig.dir.path(), ids[1], fresh));
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("agent-set.out")).contains("Not from an agent's pane"),
                                  r.q.rig.read(QStringLiteral("agent-set.out")).constData(), 10000);
        QCOMPARE(r.item(ids[1])->lead, r.leadPane);
        QCOMPARE(r.stack(ids[1])->lead, r.leadPane);

        const QJsonObject set = setLead(r, ids[1], fresh);
        QVERIFY2(set.value(QStringLiteral("ok")).toBool(), qPrintable(set.value(QStringLiteral("error")).toString()));
        const QJsonObject res = set.value(QStringLiteral("result")).toObject();
        QCOMPARE(res.value(QStringLiteral("lead")).toString(), fresh);
        QCOMPARE(res.value(QStringLiteral("stack")).toString(), sid);
        QCOMPARE(res.value(QStringLiteral("moved")).toArray(), QJsonArray{ids[1]});
        QCOMPARE(r.stack(ids[1])->lead, fresh);
        QCOMPARE(r.stack(ids[1])->leadConversation, QStringLiteral("claude:") + conv2);
        QCOMPARE(r.item(ids[1])->lead, fresh);
        QCOMPARE(r.item(ids[1])->leadConversation, QStringLiteral("claude:") + conv2);
        // The done phase keeps its lead.
        QCOMPARE(r.item(ids[0])->lead, r.leadPane);
        QCOMPARE(r.item(ids[0])->leadConversation, QStringLiteral("claude:") + conv);
        const QJsonArray answers = r.show(ids[1]).value(QStringLiteral("answers")).toArray();
        QCOMPARE(answers.size(), 1);
        const QJsonObject note = answers.first().toObject();
        QCOMPARE(note.value(QStringLiteral("kind")).toString(), QStringLiteral("lead_moved"));
        QCOMPARE(note.value(QStringLiteral("by")).toString(), QStringLiteral("you"));
        QCOMPARE(note.value(QStringLiteral("from")).toString(), r.leadPane);
        QCOMPARE(note.value(QStringLiteral("to")).toString(), fresh);
        QVERIFY2(note.value(QStringLiteral("text")).toString().startsWith(QStringLiteral("lead moved from pane ")) &&
                     note.value(QStringLiteral("text")).toString().endsWith(QStringLiteral(": set by you")),
                 qPrintable(note.value(QStringLiteral("text")).toString()));
        QVERIFY(r.show(ids[0]).value(QStringLiteral("answers")).toArray().isEmpty());

        // By the stack's id, to none: no lead, no conversation.
        const QJsonObject none = setLead(r, sid, QStringLiteral("none"));
        QVERIFY2(none.value(QStringLiteral("ok")).toBool(), qPrintable(none.value(QStringLiteral("error")).toString()));
        QVERIFY(queue::leadOf(*r.item(ids[1])).isEmpty());
        QVERIFY(r.item(ids[1])->leadConversation.isEmpty());
        QCOMPARE(r.stack(ids[1])->lead, QStringLiteral("none"));
        QCOMPARE(r.item(ids[0])->lead, r.leadPane);
        QVERIFY(!r.show(ids[1]).contains(QStringLiteral("lead")));
    }

    // A question waiting on the old lead (lead_asked) whose pane is gone goes
    // to the new lead, which answers it; the move is in the task file. A
    // worker's pane can't lead.
    void queueSetLeadAsksTheNewLeadAWaitingQuestion() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString id = r.startLead();
        QVERIFY2(!id.isEmpty(), r.q.rig.read(QStringLiteral("add.out")).constData());
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(id)->leadAsked.isEmpty(), 20000);
        const QString worker = r.show(id).value(QStringLiteral("pane")).toString();
        QVERIFY(!worker.isEmpty());
        const QJsonObject byWorker = setLead(r, id, worker);
        QVERIFY(!byWorker.value(QStringLiteral("ok")).toBool());
        QVERIFY2(byWorker.value(QStringLiteral("error")).toString().contains(QStringLiteral("can't lead")),
                 qPrintable(byWorker.value(QStringLiteral("error")).toString()));

        const QString conv2 = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString fresh = r.agentPane({QStringLiteral("claude"), QStringLiteral("--resume"), conv2}, QStringLiteral("fresh"));
        QVERIFY(mayLead(r, fresh));
        // The old lead's pane gone, its question still waiting on it (as until
        // the queue's clock next sees it).
        queue::Item asked = *r.item(id);
        const QString gone = QUuid::createUuid().toString(QUuid::WithoutBraces);
        asked.lead = gone;
        QVERIFY(queue::saveItem(r.q.qdir, asked));
        const QJsonObject set = setLead(r, id, fresh);
        QVERIFY2(set.value(QStringLiteral("ok")).toBool(), qPrintable(set.value(QStringLiteral("error")).toString()));
        QCOMPARE(set.value(QStringLiteral("result")).toObject().value(QStringLiteral("asked")).toArray(), QJsonArray{id});
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("fresh-got")).contains("merge phase 1 from the card?"),
                                  r.q.rig.read(QStringLiteral("fresh-got")).constData(), 10000);
        QVERIFY(r.q.rig.read(QStringLiteral("fresh-got")).contains("kind=\"question\""));
        QCOMPARE(r.item(id)->lead, fresh);
        QVERIFY(!r.item(id)->leadAsked.isEmpty());
        QVERIFY(!r.needsYou(id));
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(id).contains(QStringLiteral(": set by you")), 5000);
        QVERIFY(r.taskFile(id).contains(QStringLiteral("lead moved from pane ")));

        r.q.rig.write(QStringLiteral("fresh-reply"), "No: the queue never merges.");
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("worker-got")).contains("the queue never merges"),
                                  r.q.rig.read(QStringLiteral("fresh.out")).constData(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(r.item(id)->state, queue::State::Running, 5000);
    }

    // A question that fell back to you stays yours when the lead changes.
    void queueSetLeadLeavesYourQuestionYours() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("lead-die"), "");
        const QString id = r.startLead();
        QVERIFY(!id.isEmpty());
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("question")), 20000);
        QCOMPARE(r.item(id)->leadNote, QStringLiteral("Not asked the lead: its pane is closed"));
        const QString fresh = r.agentPane({QStringLiteral("claude"), QStringLiteral("--resume"),
                                           QUuid::createUuid().toString(QUuid::WithoutBraces)},
                                          QStringLiteral("fresh"));
        QVERIFY(mayLead(r, fresh));
        const QJsonObject set = setLead(r, id, fresh);
        QVERIFY2(set.value(QStringLiteral("ok")).toBool(), qPrintable(set.value(QStringLiteral("error")).toString()));
        QVERIFY(!set.value(QStringLiteral("result")).toObject().contains(QStringLiteral("asked")));
        QCOMPARE(r.item(id)->lead, fresh);
        QVERIFY(r.item(id)->leadAsked.isEmpty());
        QCOMPARE(r.item(id)->state, queue::State::Blocked);
        QTest::qWait(500);
        QVERIFY(!r.q.rig.read(QStringLiteral("fresh-got")).contains("kind=\"question\""));
    }

    // none: a question waiting on the lead is yours now, saying so.
    void queueSetLeadNoneMakesQuestionsYours() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString id = r.startLead();
        QVERIFY(!id.isEmpty());
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(id)->leadAsked.isEmpty(), 20000);
        QVERIFY(!r.needsYou(id));
        const QJsonObject set = setLead(r, id, QStringLiteral("NONE"));
        QVERIFY2(set.value(QStringLiteral("ok")).toBool(), qPrintable(set.value(QStringLiteral("error")).toString()));
        QCOMPARE(set.value(QStringLiteral("result")).toObject().value(QStringLiteral("yours")).toArray(), QJsonArray{id});
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("question")), 5000);
        QVERIFY(queue::leadOf(*r.item(id)).isEmpty());
        QVERIFY(r.item(id)->leadAsked.isEmpty());
        QCOMPARE(r.item(id)->leadNote, QStringLiteral("Not asked the lead: you set the lead to none"));
        // Too late for the old lead.
        r.q.rig.write(QStringLiteral("lead-reply"), "answer\nLate.");
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("lead.out")).contains("Only " + id.toUtf8() + "'s lead"), 5000);
    }

    // Ask an agent (docs/queue.md, "Ask an agent"), the lead's way: the lead
    // escalated, so the question is yours; asked for a draft, the lead's
    // live pane gets it (kind="draft"). queue draft is refused from any other
    // pane, even once asked; from the lead it goes into the drawer's answer
    // box (queue_show's draft), and neither unblocks the item nor reaches
    // the worker. Your Send with it records drafted_by; once the item runs
    // again, the lead's next draft is refused.
    void queueAskAgentDraftsFromTheLead() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("lead-reply"), "escalate\nA product choice.");
        const QString id = r.startLead();
        QVERIFY(!id.isEmpty());
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("question")), 20000);
        QVERIFY(r.show(id).value(QStringLiteral("draft")).isUndefined());

        // Before anything was asked, nobody drafts.
        r.pane(QStringLiteral("d=%1; \"$CTL\" queue draft %2 'Early.' --why 'Guess.' >$d/early.out 2>&1; sleep 60")
                   .arg(r.q.rig.dir.path(), id));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("early.out")).contains("Only the pane Cortland asked"), 5000);

        const QJsonObject asked = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ask_agent")},
                                               {QStringLiteral("id"), id}, {QStringLiteral("cwd"), r.q.root}});
        QVERIFY2(asked.value(QStringLiteral("ok")).toBool(), qPrintable(asked.value(QStringLiteral("error")).toString()));
        QCOMPARE(asked.value(QStringLiteral("result")).toObject().value(QStringLiteral("asked")).toString(), QStringLiteral("lead"));
        QCOMPARE(asked.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toString(), r.leadPane);
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("lead-got")).contains("kind=\"draft\""), 5000);
        // The mail is typed line by line: its later lines land after the first.
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("lead-got")).contains("cortland-ctl queue draft " + id.toUtf8()), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("lead-got")).contains("merge phase 1 from the card?"), 5000);
        QJsonObject draft = r.show(id).value(QStringLiteral("draft")).toObject();
        QCOMPARE(draft.value(QStringLiteral("state")).toString(), QStringLiteral("asking"));
        QCOMPARE(draft.value(QStringLiteral("by")).toString(), QStringLiteral("lead"));
        // Asked again while it drafts: refused. From an agent's pane: refused.
        const QJsonObject again = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ask_agent")},
                                               {QStringLiteral("id"), id}, {QStringLiteral("cwd"), r.q.root}});
        QVERIFY(!again.value(QStringLiteral("ok")).toBool());
        QVERIFY2(again.value(QStringLiteral("error")).toString().startsWith(QStringLiteral("Already asked the lead")),
                 qPrintable(again.value(QStringLiteral("error")).toString()));

        // Any other pane, on either socket, and no pane at all: refused.
        r.pane(QStringLiteral("d=%1; \"$CTL\" queue draft %2 'Stranger.' --why 'Me.' >$d/stranger.out 2>&1; "
                              "CORTLAND_SOCKET_PATH=$SANDBOX_SOCK \"$CTL\" queue draft %2 --yours 'Me.' "
                              ">$d/stranger-sandbox.out 2>&1; sleep 60")
                   .arg(r.q.rig.dir.path(), id));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("stranger.out")).contains("Only the pane Cortland asked"), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("stranger-sandbox.out")).contains("Only the pane Cortland asked"), 5000);
        const QJsonObject outside = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_draft")},
                                                 {QStringLiteral("id"), id},
                                                 {QStringLiteral("text"), QStringLiteral("Outside.")},
                                                 {QStringLiteral("why"), QStringLiteral("Me.")}});
        QVERIFY(!outside.value(QStringLiteral("ok")).toBool());
        QCOMPARE(r.show(id).value(QStringLiteral("draft")).toObject().value(QStringLiteral("state")).toString(),
                 QStringLiteral("asking"));

        // The lead's draft: in the answer box, the item still blocked, the worker none the wiser.
        r.q.rig.write(QStringLiteral("lead-draft1"), "No: the queue never merges.\nThe plan stacks phase 2 on phase 1's branch.");
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("draft1.out")).contains("answer box"),
                                  r.q.rig.read(QStringLiteral("draft1.out")).constData(), 5000);
        draft = r.show(id).value(QStringLiteral("draft")).toObject();
        QCOMPARE(draft.value(QStringLiteral("state")).toString(), QStringLiteral("in"));
        QCOMPARE(draft.value(QStringLiteral("text")).toString(), QStringLiteral("No: the queue never merges."));
        QCOMPARE(draft.value(QStringLiteral("why")).toString(), QStringLiteral("The plan stacks phase 2 on phase 1's branch."));
        QTest::qWait(1500);
        QCOMPARE(r.item(id)->state, queue::State::Blocked);
        QVERIFY(r.item(id)->leadAsked.isEmpty());
        QVERIFY(!r.q.rig.read(QStringLiteral("worker-got")).contains("never merges"));
        QVERIFY(r.show(id).value(QStringLiteral("answers")).toArray().size() == 1);  // the escalation only

        // You send it, edited: it reaches the worker, and the answers say who drafted it.
        const QString worker = r.show(id).value(QStringLiteral("pane")).toString();
        QVERIFY(!worker.isEmpty());
        const QJsonObject sent = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("pane_message")},
                                              {QStringLiteral("pane_id"), worker},
                                              {QStringLiteral("text"), QStringLiteral("No: the queue never merges, ever.")},
                                              {QStringLiteral("queue_draft"), id}});
        QVERIFY2(sent.value(QStringLiteral("ok")).toBool(), qPrintable(sent.value(QStringLiteral("error")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("worker-got")).contains("never merges, ever."), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(r.item(id)->state, queue::State::Running, 5000);
        const QJsonArray answers = r.show(id).value(QStringLiteral("answers")).toArray();
        QCOMPARE(answers.size(), 2);
        const QJsonObject mine = answers.last().toObject();
        QCOMPARE(mine.value(QStringLiteral("by")).toString(), QStringLiteral("you"));
        QCOMPARE(mine.value(QStringLiteral("kind")).toString(), QStringLiteral("answer"));
        QCOMPARE(mine.value(QStringLiteral("drafted_by")).toString(), QStringLiteral("lead"));
        QCOMPARE(mine.value(QStringLiteral("text")).toString(), QStringLiteral("No: the queue never merges, ever."));
        QVERIFY(mine.value(QStringLiteral("question")).toString().contains(QStringLiteral("merge phase 1")));
        QVERIFY(r.show(id).value(QStringLiteral("draft")).isUndefined());
        // Your answer isn't the lead's: nothing to overrule.
        const QJsonObject overrule = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_overrule")},
                                                  {QStringLiteral("id"), id},
                                                  {QStringLiteral("text"), QStringLiteral("Hm.")},
                                                  {QStringLiteral("cwd"), r.q.root}});
        QVERIFY(!overrule.value(QStringLiteral("ok")).toBool());

        // Unblocked: the lead's next draft (through the sandbox socket) is refused.
        r.q.rig.write(QStringLiteral("lead-draft2"), "Late.\nToo late.");
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("draft2.out")).contains("Only the pane Cortland asked") ||
                                      r.q.rig.read(QStringLiteral("draft2.out")).contains("doesn't wait on the question"),
                                  r.q.rig.read(QStringLiteral("draft2.out")).constData(), 5000);
        QVERIFY(r.show(id).value(QStringLiteral("draft")).isUndefined());
        QCOMPARE(r.item(id)->state, queue::State::Running);
    }

    // Ask an agent with no lead (you added the item): Cortland opens a pane
    // of [queue]'s worker, sandboxed in the item's worktree, as a drafter of
    // its task, with a brief holding the spec and the question, read-only.
    // Its draft goes into the answer box, the item stays blocked, the worker
    // gets nothing, and the pane closes; a draft sent records drafted_by.
    // Once the item runs again, asking is refused.
    void queueAskAgentOpensAPaneWithNoLead() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QJsonObject added = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_add")},
                                               {QStringLiteral("cwd"), r.q.root},
                                               {QStringLiteral("text"), QString::fromUtf8(r.q.rig.read(QStringLiteral("plan.md")))}});
        QVERIFY2(added.value(QStringLiteral("ok")).toBool(), qPrintable(added.value(QStringLiteral("error")).toString()));
        const QString id = added.value(QStringLiteral("result")).toObject().value(QStringLiteral("id")).toString();
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("question")), 20000);
        const int splitsBefore = int(r.q.window->requests(QStringLiteral("pane_split")).size());

        // It replies once the pane is open: the window (this thread) opens it meanwhile.
        auto asking = std::async(std::launch::async, [&] {
            return sendIpcSync(r.q.rig.ctrl, {{QStringLiteral("action"), QStringLiteral("queue_ask_agent")},
                                              {QStringLiteral("id"), id}, {QStringLiteral("cwd"), r.q.root}}, 15000);
        });
        QTRY_VERIFY_WITH_TIMEOUT(asking.wait_for(std::chrono::seconds(0)) == std::future_status::ready, 15000);
        const QJsonObject asked = asking.get();
        QVERIFY2(asked.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(asked).toJson()));
        QCOMPARE(asked.value(QStringLiteral("result")).toObject().value(QStringLiteral("asked")).toString(), QStringLiteral("bash"));
        const QString drafter = asked.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toString();
        QVERIFY(!drafter.isEmpty());
        const QList<QJsonObject> splits = r.q.window->requests(QStringLiteral("pane_split"));
        QCOMPARE(int(splits.size()), splitsBefore + 1);
        const QJsonObject split = splits.last();
        QVERIFY(split.value(QStringLiteral("sandbox")).toBool());
        QCOMPARE(split.value(QStringLiteral("worktree")).toString(), r.item(id)->branch);
        QVERIFY2(split.value(QStringLiteral("sandbox_ro")).toArray().first().toString().endsWith(id + QStringLiteral(".draft")),
                 qPrintable(QJsonDocument(split).toJson()));
        QCOMPARE(split.value(QStringLiteral("command")).toArray().at(1).toString(),
                 r.q.rig.dir.filePath(QStringLiteral("worker.sh")));
        // Copied whole once it ends with how to reply.
        QTRY_VERIFY_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("drafter-brief.md")).contains("Your pane closes"), 10000);
        const QByteArray brief = r.q.rig.read(QStringLiteral("drafter-brief.md"));
        QVERIFY2(brief.contains("Do phase 2.") && brief.contains("merge phase 1 from the card?") &&
                     brief.contains("cortland-ctl queue draft " + id.toUtf8()) && brief.contains("Change nothing"),
                 brief.constData());
        QCOMPARE(r.show(id).value(QStringLiteral("draft")).toObject().value(QStringLiteral("state")).toString(),
                 QStringLiteral("asking"));
        // Its task knows it as a drafter, not the item's worker.
        QTRY_VERIFY_WITH_TIMEOUT(r.taskFile(id).contains(QStringLiteral("drafter")), 5000);

        r.q.rig.write(QStringLiteral("drafter-go"), "Yes, from the card.\nThe spec says so.");
        QTRY_VERIFY2_WITH_TIMEOUT(r.q.rig.read(QStringLiteral("drafter.out")).contains("answer box"),
                                  r.q.rig.read(QStringLiteral("drafter.out")).constData(), 10000);
        const QJsonObject draft = r.show(id).value(QStringLiteral("draft")).toObject();
        QCOMPARE(draft.value(QStringLiteral("state")).toString(), QStringLiteral("in"));
        QCOMPARE(draft.value(QStringLiteral("by")).toString(), QStringLiteral("bash"));
        QCOMPARE(draft.value(QStringLiteral("text")).toString(), QStringLiteral("Yes, from the card."));
        QCOMPARE(draft.value(QStringLiteral("why")).toString(), QStringLiteral("The spec says so."));
        // Its pane closes; the item still waits on you, and the worker has nothing.
        QTRY_VERIFY_WITH_TIMEOUT(
            [&] {
                for (const QJsonObject& c : r.q.window->requests(QStringLiteral("pane_close")))
                    if (c.value(QStringLiteral("pane_id")).toString() == drafter) return true;
                return false;
            }(),
            5000);
        QCOMPARE(r.item(id)->state, queue::State::Blocked);
        QVERIFY(!r.q.rig.read(QStringLiteral("worker-got")).contains("from the card"));

        // Sent unedited: drafted by bash ([queue]'s worker command).
        const QString worker = r.show(id).value(QStringLiteral("pane")).toString();
        const QJsonObject sent = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("pane_message")},
                                              {QStringLiteral("pane_id"), worker},
                                              {QStringLiteral("text"), QStringLiteral("Yes, from the card.")},
                                              {QStringLiteral("queue_draft"), id}});
        QVERIFY(sent.value(QStringLiteral("ok")).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(r.item(id)->state, queue::State::Running, 5000);
        const QJsonArray answers = r.show(id).value(QStringLiteral("answers")).toArray();
        QCOMPARE(answers.size(), 1);
        QCOMPARE(answers.first().toObject().value(QStringLiteral("by")).toString(), QStringLiteral("you"));
        QCOMPARE(answers.first().toObject().value(QStringLiteral("drafted_by")).toString(), QStringLiteral("bash"));

        // Unblocked: asking now is refused, and so is a draft from the pane once asked.
        const QJsonObject late = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_ask_agent")},
                                              {QStringLiteral("id"), id}, {QStringLiteral("cwd"), r.q.root}});
        QVERIFY(!late.value(QStringLiteral("ok")).toBool());
        QVERIFY2(late.value(QStringLiteral("error")).toString().contains(QStringLiteral("isn't waiting on a question")),
                 qPrintable(late.value(QStringLiteral("error")).toString()));
        QVERIFY(r.show(id).value(QStringLiteral("draft")).isUndefined());
    }

    // A new pane in another conversation doesn't get the question: it's
    // yours, as when the lead's pane closes.
    void queueLeadOtherConversationMeansYou() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString conv = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QStringList ids = r.startStackLead({QStringLiteral("claude"), QStringLiteral("--resume"), conv});
        QVERIFY(ids.size() == 2 && !ids[0].isEmpty());
        const QString other = r.agentPane({QStringLiteral("claude"), QStringLiteral("--resume"),
                                           QUuid::createUuid().toString(QUuid::WithoutBraces)},
                                          QStringLiteral("other"));
        QVERIFY(!other.isEmpty());
        QTest::qWait(300);
        QVERIFY(r.run(ids[0]));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(ids[0], QStringLiteral("question")), 20000);
        QCOMPARE(r.item(ids[0])->leadNote, QStringLiteral("Not asked the lead: its pane is closed"));
        QCOMPARE(r.item(ids[0])->lead, r.leadPane);
        QCOMPARE(r.item(ids[1])->lead, r.leadPane);
        QCOMPARE(r.stack(ids[0])->lead, r.leadPane);
        QVERIFY(!r.q.rig.read(QStringLiteral("other-got")).contains("kind=\"question\""));
    }

    // Only what Cortland launched a pane with counts. The worker's own pane,
    // launched into the lead's conversation, never takes over; nor does a
    // pane whose own telemetry says its transcript is the conversation's.
    // (The lead itself, started as a bare `claude`, is recorded from its own
    // telemetry: it is the lead already.)
    void queueLeadNeedsCortlandsEvidence() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        const QString conv = QUuid::createUuid().toString(QUuid::WithoutBraces);
        // A `claude` that is worker.sh: the worker's pane runs `claude --resume <conv>`.
        const QString fake = r.q.rig.dir.filePath(QStringLiteral("claude"));
        r.workerCommand = fake.toUtf8() + " --resume " + conv.toUtf8();
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("claude"), "#!/bin/bash\nexec bash \"$(dirname \"$0\")/worker.sh\" \"$@\"\n");
        QFile::setPermissions(fake, QFile::permissions(fake) | QFileDevice::ExeUser);
        // The lead: a bare `claude`, its transcript reported before it adds.
        r.q.rig.write(QStringLiteral("lead.sh"),
                      "d=$(dirname \"$0\")\nprintf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'\n"
                      "while [ ! -e \"$d/go-add\" ]; do sleep 0.1; done\n"
                      "\"$CTL\" queue add --file \"$d/plan.md\" >\"$d/add.out\" 2>&1\n");
        r.q.rig.write(QStringLiteral("plan.md"),
                      "---\ntitle: Phase 2\ndone_when: The worker asks and gets its answer.\n---\nDo phase 2.\n");
        QVERIFY(!r.pane(QStringLiteral("exec bash ") + r.q.rig.dir.filePath(QStringLiteral("lead.sh")), r.leadPane,
                        {QStringLiteral("claude")})
                     .isEmpty());
        const QString transcript = QDir::homePath() + QStringLiteral("/.claude/projects/-repo/") + conv + QStringLiteral(".jsonl");
        auto report = [&](const QString& pane) {
            return r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("reset_telemetry")},
                                {QStringLiteral("pane_id"), pane}, {QStringLiteral("log_path"), transcript}});
        };
        QTRY_VERIFY_WITH_TIMEOUT(report(r.leadPane).value(QStringLiteral("ok")).toBool(), 5000);
        r.q.rig.write(QStringLiteral("go-add"), "");
        QString id;
        QTRY_VERIFY_WITH_TIMEOUT(!(id = queue::loadItems(r.q.qdir).value(0).id).isEmpty(), 10000);
        QCOMPARE(r.item(id)->leadConversation, QStringLiteral("claude:") + conv);
        QTest::qWait(800);  // its pane is gone

        // A pane that only says it has the conversation.
        const QString says = r.agentPane({QStringLiteral("claude")}, QStringLiteral("says"));
        QVERIFY(!says.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(report(says).value(QStringLiteral("ok")).toBool(), 5000);
        QVERIFY(r.run(id));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("question")), 20000);
        QCOMPARE(r.item(id)->leadNote, QStringLiteral("Not asked the lead: its pane is closed"));
        QCOMPARE(r.item(id)->lead, r.leadPane);
        QVERIFY(!r.q.rig.read(QStringLiteral("says-got")).contains("kind=\"question\""));
        // The worker did run in the conversation (so it was a candidate but for being the worker).
        QVERIFY(QFile::exists(r.q.rig.dir.filePath(QStringLiteral("worker-answer.out"))));
    }

    // Two panes in the lead's conversation: Cortland can't tell which one
    // leads, so the question is yours.
    void queueLeadTwoPanesSameConversationMeansYou() {
        LeadRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        const QString conv = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QStringList ids = r.startStackLead({QStringLiteral("claude"), QStringLiteral("--resume"), conv});
        QVERIFY(ids.size() == 2 && !ids[0].isEmpty());
        const QString one = r.agentPane({QStringLiteral("claude"), QStringLiteral("--resume"), conv}, QStringLiteral("one"));
        const QString two = r.agentPane({QStringLiteral("claude"), QStringLiteral("-r"), conv}, QStringLiteral("two"));
        QVERIFY(!one.isEmpty() && !two.isEmpty());
        QTest::qWait(300);
        QVERIFY(r.run(ids[0]));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(ids[0], QStringLiteral("question")), 20000);
        QCOMPARE(r.item(ids[0])->leadNote,
                 QStringLiteral("Not asked the lead: its pane is closed, and 2 panes have its conversation"));
        QCOMPARE(r.item(ids[0])->lead, r.leadPane);
        QCOMPARE(r.stack(ids[0])->lead, r.leadPane);
        QVERIFY(!r.q.rig.read(QStringLiteral("one-got")).contains("kind=\"question\""));
        QVERIFY(!r.q.rig.read(QStringLiteral("two-got")).contains("kind=\"question\""));
    }

    // Prompts and sandbox denials never go to the lead, live as it is.
    void queuePromptsAndDenialsSkipTheLead() {
        for (const QByteArray mode : {QByteArray("prompt"), QByteArray("sandbox")}) {
            LeadRig r;
            if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
            wire(r.q.rig);
            QVERIFY(r.ready(""));
            r.q.rig.write(QStringLiteral("worker-mode"), mode);
            const QString id = r.startLead();
            QVERIFY(!id.isEmpty());
            QVERIFY(r.run(id));
            QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QString::fromUtf8(mode)), 20000);
            QVERIFY(r.item(id)->leadAsked.isEmpty());
            QVERIFY(r.item(id)->leadNote.isEmpty());
            QTest::qWait(300);
            QVERIFY2(!r.q.rig.read(QStringLiteral("lead-got")).contains("kind=\"question\""),
                     r.q.rig.read(QStringLiteral("lead-got")).constData());
        }
    }

    // After a restart (a fresh cortlandd, the item files on disk): a
    // question asked of a lead before it. The lead answers or escalates
    // before any queue action has loaded the repository; one whose lead's
    // pane is gone is yours, one whose lead is open still waits on it.
    void queueLeadAnswersRightAfterARestart() {
        AskedRig a;
        wire(a.r.q.rig);
        if (!QFileInfo(a.r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        QVERIFY(a.ready());
        const QString lead = a.lead(QStringLiteral("answer"), QStringLiteral("qrsta"));
        const QString worker = a.r.pane(QStringLiteral("sleep 60"));
        QVERIFY(!lead.isEmpty() && !worker.isEmpty());
        // Its task, as a takeover hands it over (after the panes, so no pane
        // spawn has loaded the queue from it).
        taskboard::Task t;
        t.id = QStringLiteral("trsta");
        t.title = QStringLiteral("Queue qrsta");
        t.leadPane = QStringLiteral("queue:") + a.root;
        t.queueItem = QStringLiteral("qrsta");
        t.file = a.r.q.rig.dir.filePath(QStringLiteral("trsta.md"));
        t.created = QDateTime::currentDateTimeUtc();
        taskboard::Worker w;
        w.id = QStringLiteral("trsta.1");
        w.paneId = worker;
        w.status = QStringLiteral("waiting on lead");
        t.workers << w;
        QMetaObject::invokeMethod(a.r.q.rig.daemon->server, [&] { a.r.q.rig.daemon->server->insertTaskForTest(t); },
                                  Qt::BlockingQueuedConnection);
        a.asked(QStringLiteral("qrsta"), lead, t.id, w.id);
        a.r.q.rig.write(QStringLiteral("go"), "");
        QTRY_VERIFY_WITH_TIMEOUT(!a.r.q.rig.read(QStringLiteral("lead.out")).isEmpty(), 10000);
        QVERIFY2(a.r.q.rig.read(QStringLiteral("lead.out")).contains("\"answered\": true"),
                 a.r.q.rig.read(QStringLiteral("lead.out")).constData());
        // (It reaches the worker and runs the item again as in
        // queueQuestionGoesToTheLeadFirst.)
        const QJsonArray answers = a.r.show(QStringLiteral("qrsta")).value(QStringLiteral("answers")).toArray();
        QCOMPARE(answers.size(), 1);
        QCOMPARE(answers.first().toObject().value(QStringLiteral("text")).toString(), QStringLiteral("Use the stack."));
    }

    void queueLeadEscalatesRightAfterARestart() {
        AskedRig a;
        wire(a.r.q.rig);
        if (!QFileInfo(a.r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        QVERIFY(a.ready());
        // No task names its queue: found from the lead's own repository.
        const QString lead = a.lead(QStringLiteral("escalate"), QStringLiteral("qrstb"));
        QVERIFY(!lead.isEmpty());
        a.asked(QStringLiteral("qrstb"), lead);
        // A stranger's pane still can't.
        a.r.pane(QStringLiteral("d=%1; \"$CTL\" queue escalate qrstb 'Stranger.' >$d/stranger.out 2>&1; sleep 60")
                     .arg(a.r.q.rig.dir.path()));
        QTRY_VERIFY2_WITH_TIMEOUT(a.r.q.rig.read(QStringLiteral("stranger.out")).contains("Only qrstb's lead"),
                                  a.r.q.rig.read(QStringLiteral("stranger.out")).constData(), 5000);
        QVERIFY(!a.r.item(QStringLiteral("qrstb"))->leadAsked.isEmpty());
        a.r.q.rig.write(QStringLiteral("go"), "");
        QTRY_VERIFY2_WITH_TIMEOUT(a.r.item(QStringLiteral("qrstb"))->leadAsked.isEmpty(),
                                  a.r.q.rig.read(QStringLiteral("lead.out")).constData(), 10000);
        QCOMPARE(a.r.item(QStringLiteral("qrstb"))->leadNote, QStringLiteral("The lead escalated: Use the stack."));
        QTRY_VERIFY_WITH_TIMEOUT(a.r.needsYou(QStringLiteral("qrstb")), 5000);
    }

    void queueLeadGoneAtARestartIsYours() {
        AskedRig a;
        wire(a.r.q.rig);
        QVERIFY(a.ready());
        const QString open = a.r.pane(QStringLiteral("sleep 60"));
        QVERIFY(!open.isEmpty());
        a.asked(QStringLiteral("qrstc"), QUuid::createUuid().toString(QUuid::WithoutBraces));  // its pane is gone
        a.asked(QStringLiteral("qrstd"), open);
        QVERIFY(a.r.q.status().contains(QStringLiteral("running")));  // the first queue action
        QTRY_VERIFY_WITH_TIMEOUT(a.r.item(QStringLiteral("qrstc"))->leadAsked.isEmpty(), 5000);
        const queue::Item it = *a.r.item(QStringLiteral("qrstc"));
        QCOMPARE(it.state, queue::State::Blocked);
        QCOMPARE(it.leadNote, QStringLiteral("The lead stopped: Cortland restarted before it answered"));
        QTRY_VERIFY_WITH_TIMEOUT(a.r.needsYou(QStringLiteral("qrstc")), 5000);
        QVERIFY(!a.r.item(QStringLiteral("qrstd"))->leadAsked.isEmpty());
        QVERIFY(!a.r.needsYou(QStringLiteral("qrstd")));
    }

    void queueReviewFromBeforeARestartIsYours() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        auto reviewing = [&](const QString& id, const QString& started) {
            queue::Item it;
            it.id = id;
            it.title = QStringLiteral("item ") + id;
            it.state = queue::State::Review;
            it.task = QStringLiteral("tgone");
            it.checks = QStringLiteral("pass");
            it.reviewRound = 1;
            it.reviewStarted = started;
            it.reviewer = QStringLiteral("tgone.2");
            queue::saveItem(q.qdir, it);
        };
        reviewing(QStringLiteral("qrevd"), QStringLiteral("2026-01-02T03:04:05.000Z"));
        reviewing(QStringLiteral("qreve"), QDateTime::currentDateTimeUtc().addSecs(60).toString(Qt::ISODateWithMs));
        QVERIFY(q.status().contains(QStringLiteral("running")));  // the first queue action
        QTRY_VERIFY_WITH_TIMEOUT(!queue::loadItem(q.qdir, QStringLiteral("qrevd"))->verdict.isEmpty(), 5000);
        const queue::Item it = *queue::loadItem(q.qdir, QStringLiteral("qrevd"));
        QCOMPARE(it.state, queue::State::Review);
        QCOMPARE(it.verdict, QStringLiteral("needs_you"));
        QVERIFY2(it.verdictText.startsWith(QStringLiteral("The reviewer stopped: Cortland restarted")), qPrintable(it.verdictText));
        QVERIFY(!queue::reviewing(it));
        QVERIFY(queue::reviewing(*queue::loadItem(q.qdir, QStringLiteral("qreve"))));
    }

    // A running item whose worker's pane closes without the worker
    // reporting (you close its pane or tab, or `task close`): its session
    // ends with no exit event, and the item goes to review, as an exit
    // does, so Retry and Drop work. Uncommitted work stays in its worktree
    // and the reason says so. While the worker is alive it's left alone.
    void queueWorkerPaneClosedGoesToReview() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        const QString id = QStringLiteral("qgone");
        q.add(id);
        QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, id)->state == queue::State::Running, 15000);
        QCOMPARE(q.window->byPane.size(), 1);
        const QString pane = q.window->byPane.keys().first();
        // Its worktree, with work not yet committed.
        const queue::Item running = *queue::loadItem(q.qdir, id);
        q.rig.git({QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("-q"), running.worktree, running.branch});
        QVERIFY(QFileInfo(running.worktree).isDir());
        {
            QFile f(QDir(running.worktree).filePath(QStringLiteral("half-done.txt")));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("work\n");
        }

        // Alive: left alone across the queue clock's sweeps.
        QTest::qWait(5500);
        QCOMPARE(queue::loadItem(q.qdir, id)->state, queue::State::Running);

        // You close its pane: the window ends its session.
        q.window->byPane.value(pane)->closeSession();
        QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, id)->state == queue::State::Review, 5000);
        const queue::Item it = *queue::loadItem(q.qdir, id);
        QVERIFY2(it.reason.startsWith(QStringLiteral("the worker's pane closed before it reported")), qPrintable(it.reason));
        QVERIFY2(it.reason.contains(QStringLiteral("uncommitted changes are left in the worktree")), qPrintable(it.reason));
        QVERIFY(QFileInfo::exists(QDir(running.worktree).filePath(QStringLiteral("half-done.txt"))));
        // The task says so too.
        const QJsonObject task = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                            {QStringLiteral("task"), it.task}})
                                     .value(QStringLiteral("result")).toObject();
        QCOMPARE(task.value(QStringLiteral("workers")).toArray().first().toObject().value(QStringLiteral("status")).toString(),
                 QStringLiteral("closed"));
        // Retry is open to it now.
        const QJsonObject retried = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_retry")},
                                               {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}});
        QVERIFY2(retried.value(QStringLiteral("ok")).toBool(), qPrintable(retried.value(QStringLiteral("error")).toString()));
    }

    // After a restart (a fresh cortlandd, the item files on disk): a running
    // item whose worker's session didn't survive goes to review at the
    // first queue action; one whose worker's session is still here (a
    // takeover's) stays running.
    void queueWorkerGoneAtARestartGoesToReview() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        // A live worker, its task as a takeover hands it over.
        const QString livePane = QStringLiteral("5c0ffee5-b73d-4274-a640-e9004d48c047");
        DaemonPty worker;
        worker.setWindowToken(q.win.windowToken());
        worker.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), livePane}, {QStringLiteral("cwd"), q.rig.repo}});
        QVERIFY2(worker.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 120")},
                              q.rig.repo, {}, 80, 24, 0, 0),
                 qPrintable(worker.lastError()));
        taskboard::Task t;
        t.id = QStringLiteral("tlive");
        t.title = QStringLiteral("Queue qlive");
        t.leadPane = QStringLiteral("queue:") + q.root;
        t.queueItem = QStringLiteral("qlive");
        t.file = q.rig.dir.filePath(QStringLiteral("tlive.md"));
        t.created = QDateTime::currentDateTimeUtc();
        taskboard::Worker w;
        w.id = QStringLiteral("tlive.1");
        w.role = QStringLiteral("qlive");
        w.paneId = livePane;
        w.status = QStringLiteral("working");
        t.workers << w;
        QMetaObject::invokeMethod(q.rig.daemon->server, [&] { q.rig.daemon->server->insertTaskForTest(t); },
                                  Qt::BlockingQueuedConnection);
        auto running = [&](const QString& id, const QString& task, const QString& workerId) {
            queue::Item it;
            it.id = id;
            it.title = QStringLiteral("item ") + id;
            it.state = queue::State::Running;
            it.task = task;
            it.workerId = workerId;
            // Started before this cortlandd, well within [queue] timeout's 3h.
            it.started = QDateTime::currentDateTimeUtc().addSecs(-60).toString(Qt::ISODate);
            queue::saveItem(q.qdir, it);
        };
        running(QStringLiteral("qlive"), t.id, w.id);
        running(QStringLiteral("qdead"), QStringLiteral("tdead"), QStringLiteral("tdead.1"));  // its task and pane are gone

        QVERIFY(q.status().contains(QStringLiteral("running")));  // the first queue action
        QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, QStringLiteral("qdead"))->state == queue::State::Review, 5000);
        const queue::Item dead = *queue::loadItem(q.qdir, QStringLiteral("qdead"));
        QCOMPARE(dead.reason, QStringLiteral("the worker's session is gone: Cortland restarted before it reported"));
        // The live one, across a sweep of the queue clock.
        QTest::qWait(5500);
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qlive"))->state, queue::State::Running);
        DaemonPty::killAllSessions(q.rig.sock);
    }

    // Resume (docs/queue.md, "Resume"): a fake agent CLI named `name` in the
    // rig's bin/, which the window runs as a command pane: each launch's argv
    // goes to <name>-args-<n> (n from 1), it's an agent by OSC 666, and what's
    // typed to it goes to <name>-got. It never reports, so its item runs on.
    static QString fakeAgentCli(QueueTabRig& q, const QString& name) {
        const QString d = q.rig.dir.path();
        q.rig.write(QStringLiteral("bin/") + name,
                    QStringLiteral("#!/bin/bash\nd=%1\nn=1; while [ -e \"$d/%2-args-$n\" ]; do n=$((n+1)); done\n"
                                   "printf '%s\\n' \"$@\" >\"$d/%2-args-$n\"\n"
                                   "printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'\n"
                                   "while IFS= read -r line; do printf '%s\\n' \"$line\" >>\"$d/%2-got\"; done\n")
                        .arg(d, name)
                        .toUtf8());
        const QString path = q.rig.dir.filePath(QStringLiteral("bin/") + name);
        QFile::setPermissions(path, QFile::permissions(path) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        q.window->runCommands = true;
        q.window->commandPanes = true;
        q.window->env = {QStringLiteral("CORTLAND_SOCKET_PATH=") + q.rig.ctrl, QStringLiteral("PATH=/usr/bin:/bin")};
        return path;
    }
    // An item whose worker is `worker`, approved as your Mark ready does, started.
    static bool startResumable(QueueTabRig& q, const QString& id, const QString& worker) {
        q.add(id);
        auto it = queue::loadItem(q.qdir, id);
        if (!it) return false;
        it->worker = worker;
        queue::saveItem(q.qdir, *it);
        if (!queue::TrustStore().trust(q.root, *it)) return false;
        const QJsonObject started = q.start();
        if (!started.value(QStringLiteral("ok")).toBool()) {
            qWarning("queue_start: %s", QJsonDocument(started).toJson().constData());
            return false;
        }
        return QTest::qWaitFor([&] {
            const auto x = queue::loadItem(q.qdir, id);
            return x && x->state == queue::State::Running && !q.window->byPane.isEmpty();
        }, 15000);
    }
    // Its worktree, as the window makes it when it opens the worker's pane.
    static QString makeWorktree(QueueTabRig& q, const QString& id) {
        const queue::Item it = *queue::loadItem(q.qdir, id);
        if (!QFileInfo(it.worktree).isDir())
            q.rig.git({QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("-q"), it.worktree, it.branch});
        return it.worktree;
    }
    static void reportTranscript(QueueTabRig& q, const QString& pane, const QString& logPath) {
        telemetry::TranscriptUsage u;
        u.model = QStringLiteral("claude-opus-4-1");
        u.inputTokens = 10;
        u.outputTokens = 5;
        u.assistantResponses = 1;
        u.userPrompts = 1;
        const QJsonObject r = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("report_telemetry")},
                                         {QStringLiteral("pane_id"), pane},
                                         {QStringLiteral("log_path"), logPath},
                                         {QStringLiteral("telemetry"),
                                          QString::fromUtf8(QJsonDocument(u.toJson()).toJson(QJsonDocument::Compact))}});
        QVERIFY2(r.value(QStringLiteral("ok")).toBool(), qPrintable(r.value(QStringLiteral("error")).toString()));
    }
    // A request whose reply waits on the window (a pane it opens): sent off
    // this thread, whose events the window needs meanwhile.
    static QJsonObject ipcWhileWindowWorks(QueueTabRig& q, const QJsonObject& req) {
        const QString sock = q.rig.ctrl;
        QFuture<QJsonObject> f = QtConcurrent::run([sock, req] { return sendIpcSync(sock, req, 15000); });
        QTest::qWaitFor([&] { return f.isFinished(); }, 20000);
        return f.isFinished() ? f.result() : QJsonObject{};
    }
    static QJsonObject listed(QueueTabRig& q, const QString& id) {
        const QJsonArray items = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_list")}, {QStringLiteral("cwd"), q.root}})
                                     .value(QStringLiteral("result")).toObject().value(QStringLiteral("items")).toArray();
        for (const QJsonValue& v : items)
            if (v.toObject().value(QStringLiteral("id")).toString() == id) return v.toObject();
        return {};
    }
    static QJsonObject shown(QueueTabRig& q, const QString& id) {
        return q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_show")}, {QStringLiteral("id"), id},
                          {QStringLiteral("cwd"), q.root}})
            .value(QStringLiteral("result")).toObject().value(QStringLiteral("item")).toObject();
    }
    // Closes the item's worker's pane, as you'd close it (or a restart ends
    // its session): it goes to review.
    static bool workerGone(QueueTabRig& q, const QString& id, const QString& pane) {
        if (DaemonPty* p = q.window->byPane.value(pane)) p->closeSession();
        return QTest::qWaitFor([&] { return queue::loadItem(q.qdir, id)->state == queue::State::Review; }, 10000);
    }

    // A worker's conversation is recorded once known (claude's and codex's
    // from the transcript its telemetry names, agy's from its launch argv),
    // and shown by queue show. Once its session is gone, Resume (refused from
    // an agent's pane) launches its agent's resume command in the same
    // worktree, branch and sandbox, as the same task and role, in the queue's
    // tab; the item runs again, and it's logged. Then Send back on it, gone
    // again, resumes it once more and delivers the feedback.
    void queueResumeRelaunchesInItsConversation_data() {
        QTest::addColumn<QString>("agent");
        QTest::newRow("claude") << QStringLiteral("claude");
        QTest::newRow("codex") << QStringLiteral("codex");
        QTest::newRow("agy") << QStringLiteral("agy");
    }
    void queueResumeRelaunchesInItsConversation() {
        QFETCH(QString, agent);
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready("auto_resume = 0\n"));  // resumed by hand here, not by itself
        const QString bin = fakeAgentCli(q, agent);
        const QString conv = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString id = QStringLiteral("qresa");
        const QString worker = agent == QLatin1String("agy") ? bin + QStringLiteral(" --conversation ") + conv
                                                             : bin + QStringLiteral(" --model m1");
        QVERIFY(startResumable(q, id, worker));
        const QString pane = q.window->byPane.keys().first();
        if (agent == QLatin1String("claude"))
            reportTranscript(q, pane, QStringLiteral("/home/me/.claude/projects/-r/") + conv + QStringLiteral(".jsonl"));
        else if (agent == QLatin1String("codex"))
            reportTranscript(q, pane, QStringLiteral("/home/me/.codex/sessions/2026/12/12/rollout-2026-12-12T10-00-00-") +
                                          conv + QStringLiteral(".jsonl"));
        const QString want = agent + QLatin1Char(':') + conv;
        QTRY_COMPARE_WITH_TIMEOUT(queue::loadItem(q.qdir, id)->workerConversation, want, 10000);
        QCOMPARE(shown(q, id).value(QStringLiteral("worker_conversation")).toString(), want);
        const queue::Item before = *queue::loadItem(q.qdir, id);
        const QString worktree = makeWorktree(q, id);
        QVERIFY(QFileInfo(worktree).isDir());
        // Running: nothing to resume.
        QVERIFY(!listed(q, id).value(QStringLiteral("resumable")).toBool());

        QVERIFY(workerGone(q, id, pane));
        QVERIFY(listed(q, id).value(QStringLiteral("resumable")).toBool());
        // Not from an agent's pane (a sandboxed one here).
        const QJsonObject refused = sendIpcSync(cortlandd::sandboxControlSocketPath(q.rig.ctrl),
                                                {{QStringLiteral("action"), QStringLiteral("queue_resume")},
                                                 {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}},
                                                15000);
        QVERIFY(!refused.value(QStringLiteral("ok")).toBool());
        QVERIFY2(refused.value(QStringLiteral("error")).toString().contains(QStringLiteral("Not from an agent's pane")),
                 qPrintable(refused.value(QStringLiteral("error")).toString()));
        QCOMPARE(queue::loadItem(q.qdir, id)->state, queue::State::Review);

        const int splitsBefore = q.splits().size();
        const QJsonObject resumed = ipcWhileWindowWorks(q, {{QStringLiteral("action"), QStringLiteral("queue_resume")},
                                                            {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}});
        QVERIFY2(resumed.value(QStringLiteral("ok")).toBool(), qPrintable(resumed.value(QStringLiteral("error")).toString()));
        QCOMPARE(resumed.value(QStringLiteral("result")).toObject().value(QStringLiteral("state")).toString(),
                 QStringLiteral("running"));
        QCOMPARE(q.splits().size(), splitsBefore + 1);
        const QJsonObject split = q.splits().last();
        QStringList argv;
        for (const QJsonValue& v : split.value(QStringLiteral("command")).toArray()) argv << v.toString();
        const QString prompt = queue::resumePrompt(before);
        QVERIFY(prompt.contains(id) && prompt.contains(before.title));
        QStringList expected;
        if (agent == QLatin1String("claude"))
            expected = {bin, QStringLiteral("--model"), QStringLiteral("m1"), QStringLiteral("--resume"), conv, prompt};
        else if (agent == QLatin1String("codex"))
            expected = {bin, QStringLiteral("--model"), QStringLiteral("m1"), QStringLiteral("resume"), conv, prompt};
        else
            expected = {bin, QStringLiteral("--conversation"), conv, prompt};
        QCOMPARE(argv, expected);
        // In the item's worktree and branch, sandboxed as before, in the queue's tab.
        QCOMPARE(split.value(QStringLiteral("worktree")).toString(), before.branch);
        QCOMPARE(split.value(QStringLiteral("worktree_repo")).toString(), q.root);
        QCOMPARE(split.value(QStringLiteral("sandbox")).toBool(), true);
        QCOMPARE(split.value(QStringLiteral("new_tab_title")).toString(), QueueTabRig::title(id));
        const queue::Item after = *queue::loadItem(q.qdir, id);
        QCOMPARE(after.state, queue::State::Running);
        QCOMPARE(after.task, before.task);
        QCOMPARE(after.branch, before.branch);
        QCOMPARE(after.worktree, before.worktree);
        QVERIFY(after.workerId != before.workerId);
        QVERIFY(after.reason.isEmpty());
        const QJsonObject task = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                            {QStringLiteral("task"), after.task}})
                                     .value(QStringLiteral("result")).toObject();
        bool sameRole = false;
        for (const QJsonValue& w : task.value(QStringLiteral("workers")).toArray())
            if (w.toObject().value(QStringLiteral("id")).toString() == after.workerId)
                sameRole = w.toObject().value(QStringLiteral("role")).toString() == id;
        QVERIFY(sameRole);
        // The resumed agent got the prompt first; logged in the task file and the answers.
        QTRY_VERIFY_WITH_TIMEOUT(q.rig.read(agent + QStringLiteral("-args-2")).contains(prompt.toUtf8()), 10000);
        auto taskText = [&] {
            QFile f(QDir(taskboard::tasksDir(q.root, q.root)).filePath(after.task + QStringLiteral(".md")));
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };
        QTRY_VERIFY_WITH_TIMEOUT(taskText().contains(QStringLiteral("Resumed %1's worker (was %2)").arg(id, before.workerId)),
                                 5000);
        const QJsonArray answers = shown(q, id).value(QStringLiteral("answers")).toArray();
        QVERIFY(!answers.isEmpty());
        QCOMPARE(answers.last().toObject().value(QStringLiteral("kind")).toString(), QStringLiteral("resume"));
        QCOMPARE(answers.last().toObject().value(QStringLiteral("by")).toString(), QStringLiteral("you"));
        QCOMPARE(queue::loadItem(q.qdir, id)->workerConversation, want);

        // Gone again, then Send back: resumed, and the feedback delivered.
        QString pane2;
        QTRY_VERIFY_WITH_TIMEOUT(q.window->byPane.size() == 2, 5000);
        for (const QString& p : q.window->byPane.keys())
            if (p != pane) pane2 = p;
        QTRY_VERIFY_WITH_TIMEOUT(listed(q, id).contains(QStringLiteral("pane")), 5000);
        QVERIFY(workerGone(q, id, pane2));
        const QJsonObject sent = ipcWhileWindowWorks(q, {{QStringLiteral("action"), QStringLiteral("queue_send_back")},
                                                         {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root},
                                                         {QStringLiteral("text"), QStringLiteral("Add the empty case.")}});
        QVERIFY2(sent.value(QStringLiteral("ok")).toBool(), qPrintable(sent.value(QStringLiteral("error")).toString()));
        QVERIFY(sent.value(QStringLiteral("result")).toObject().value(QStringLiteral("resumed")).toBool());
        QCOMPARE(queue::loadItem(q.qdir, id)->state, queue::State::Running);
        QTRY_VERIFY_WITH_TIMEOUT(q.rig.read(agent + QStringLiteral("-args-3")).contains(prompt.toUtf8()), 10000);
        QTRY_VERIFY2_WITH_TIMEOUT(q.rig.read(agent + QStringLiteral("-got")).contains("Add the empty case."),
                                  q.rig.read(agent + QStringLiteral("-got")).constData(), 10000);
        QVERIFY(q.rig.read(agent + QStringLiteral("-got")).contains("kind=\"feedback\""));
    }

    // Resume needs the worker's conversation and its worktree: without
    // either it's refused with the reason (and not offered), Send back
    // refuses as before, and Retry and Drop work as before.
    void queueResumeRefusedWithoutConversationOrWorktree() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        const QString bin = fakeAgentCli(q, QStringLiteral("claude"));
        const QString id = QStringLiteral("qres2");
        QVERIFY(startResumable(q, id, bin));  // a bare claude, no telemetry: its conversation is unknown
        const QString pane = q.window->byPane.keys().first();
        makeWorktree(q, id);
        QVERIFY(workerGone(q, id, pane));
        QVERIFY(queue::loadItem(q.qdir, id)->workerConversation.isEmpty());
        const QJsonObject row = listed(q, id);
        QVERIFY(!row.value(QStringLiteral("resumable")).toBool());
        QVERIFY2(row.value(QStringLiteral("resume_note")).toString().contains(QStringLiteral("doesn't know")),
                 qPrintable(row.value(QStringLiteral("resume_note")).toString()));
        const int splitsBefore = q.splits().size();
        const QJsonObject r = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_resume")},
                                         {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}});
        QVERIFY(!r.value(QStringLiteral("ok")).toBool());
        QCOMPARE(r.value(QStringLiteral("error")).toString(),
                 QStringLiteral("Cortland doesn't know qres2's worker's conversation, so it can't resume it: retry it instead"));
        const QJsonObject sb = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_send_back")},
                                          {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root},
                                          {QStringLiteral("text"), QStringLiteral("More.")}});
        QVERIFY(!sb.value(QStringLiteral("ok")).toBool());
        QVERIFY2(sb.value(QStringLiteral("error")).toString().contains(QStringLiteral("worker has ended")),
                 qPrintable(sb.value(QStringLiteral("error")).toString()));
        QCOMPARE(q.splits().size(), splitsBefore);

        // Known, but its worktree gone: refused with that reason.
        auto it = *queue::loadItem(q.qdir, id);
        it.workerConversation = QStringLiteral("claude:") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        queue::saveItem(q.qdir, it);
        QVERIFY(listed(q, id).value(QStringLiteral("resumable")).toBool());
        q.rig.git({QStringLiteral("worktree"), QStringLiteral("remove"), QStringLiteral("--force"), it.worktree});
        QVERIFY(!QFileInfo(it.worktree).exists());
        QVERIFY(listed(q, id).value(QStringLiteral("resume_note")).toString().contains(QStringLiteral("worktree is gone")));
        const QJsonObject r2 = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_resume")},
                                          {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}});
        QVERIFY(!r2.value(QStringLiteral("ok")).toBool());
        QVERIFY2(r2.value(QStringLiteral("error")).toString().contains(QStringLiteral("worktree is gone")),
                 qPrintable(r2.value(QStringLiteral("error")).toString()));
        QCOMPARE(q.splits().size(), splitsBefore);
        // Retry works as before.
        const QJsonObject retried = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_retry")},
                                               {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}});
        QVERIFY2(retried.value(QStringLiteral("ok")).toBool(), qPrintable(retried.value(QStringLiteral("error")).toString()));
        QVERIFY(queue::loadItem(q.qdir, id)->workerConversation.isEmpty());
    }

    // Resume from an agent's own pane (not sandboxed): refused, as the
    // queue's other actions are; the item stays as it was.
    void queueResumeRefusedFromAnAgentPane() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        const QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        q.add(QStringLiteral("qres3"));
        auto it = *queue::loadItem(q.qdir, QStringLiteral("qres3"));
        it.state = queue::State::Review;
        it.workerConversation = QStringLiteral("claude:") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        queue::saveItem(q.qdir, it);
        const QString paneId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString out = q.rig.dir.filePath(QStringLiteral("agent-resume.out"));
        DaemonPty agentPane;
        agentPane.setWindowToken(q.win.windowToken());
        agentPane.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), paneId}, {QStringLiteral("cwd"), q.root},
                                              {QStringLiteral("argv"), QJsonArray{QStringLiteral("claude")}}});
        const QString script = QStringLiteral("printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'; sleep 1; "
                                              "\"%1\" queue resume qres3 >\"%2\" 2>&1; sleep 60")
                                   .arg(ctl, out);
        QVERIFY(agentPane.start(QStringLiteral("/bin/bash"), {QStringLiteral("-c"), script}, q.root,
                                {QStringLiteral("CORTLAND_SOCKET_PATH=") + q.rig.ctrl, QStringLiteral("PATH=/usr/bin:/bin"),
                                 QStringLiteral("CORTLAND_PANE_ID=") + paneId},
                                80, 24, 0, 0));
        QTRY_VERIFY_WITH_TIMEOUT(!q.rig.read(QStringLiteral("agent-resume.out")).isEmpty(), 15000);
        QVERIFY2(q.rig.read(QStringLiteral("agent-resume.out")).contains("Not from an agent's pane"),
                 q.rig.read(QStringLiteral("agent-resume.out")).constData());
        QCOMPARE(queue::loadItem(q.qdir, QStringLiteral("qres3"))->state, queue::State::Review);
    }

    // Phase 2: a fake claude (fakeAgentCli's) that, launched to resume a
    // conversation (--resume), reports at once with cortland-ctl; launched
    // otherwise, it never reports.
    static QString fakeAgentReportingOnResume(QueueTabRig& q, const QString& ctl) {
        const QString bin = fakeAgentCli(q, QStringLiteral("claude"));
        const QString d = q.rig.dir.path();
        q.rig.write(QStringLiteral("bin/claude"),
                    QStringLiteral("#!/bin/bash\nd=%1\nn=1; while [ -e \"$d/claude-args-$n\" ]; do n=$((n+1)); done\n"
                                   "printf '%s\\n' \"$@\" >\"$d/claude-args-$n\"\n"
                                   "printf '\\033]666;vte.ext.cortland.agent=busy\\033\\\\'\n"
                                   "case \" $* \" in *\" --resume \"*) sleep 0.5; \"$CTL\" report 'Resumed and done.' "
                                   ">>\"$d/report.out\" 2>&1;; esac\n"
                                   "while IFS= read -r line; do printf '%s\\n' \"$line\" >>\"$d/claude-got\"; done\n")
                        .arg(d)
                        .toUtf8());
        q.window->env << QStringLiteral("CTL=") + ctl;
        return bin;
    }
    // A started item whose worker's conversation is known (from its
    // telemetry, as claude's is) and whose worktree is there.
    static QString startWithConversation(QueueTabRig& q, const QString& id, const QString& worker) {
        if (!startResumable(q, id, worker)) return {};
        const QString pane = q.window->byPane.keys().first();
        const QString conv = QUuid::createUuid().toString(QUuid::WithoutBraces);
        reportTranscript(q, pane, QStringLiteral("/home/me/.claude/projects/-r/") + conv + QStringLiteral(".jsonl"));
        if (!QTest::qWaitFor([&] { return queue::loadItem(q.qdir, id)->workerConversation == "claude:" + conv; }, 10000))
            return {};
        makeWorktree(q, id);
        return conv;
    }
    static QString taskFileOf(QueueTabRig& q, const QString& id) {
        QFile f(QDir(taskboard::tasksDir(q.root, q.root)).filePath(queue::loadItem(q.qdir, id)->task + QStringLiteral(".md")));
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }

    // [queue] auto_resume: a running item whose worker is killed mid-run
    // (its pane closed) is resumed by itself in its conversation, as Resume
    // does, without going to review; the resumed worker reports, and the
    // item goes on to its checks and review as any report does.
    void queueGoneWorkerResumesByItselfAndReports() {
        QueueTabRig q;
        wire(q.rig);
        const QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        QVERIFY(q.ready("review = \"off\"\n"));
        const QString bin = fakeAgentReportingOnResume(q, ctl);
        const QString id = QStringLiteral("qauto");
        const QString conv = startWithConversation(q, id, bin + QStringLiteral(" --model m1"));
        QVERIFY(!conv.isEmpty());
        const queue::Item before = *queue::loadItem(q.qdir, id);
        const QString pane = q.window->byPane.keys().first();

        q.window->byPane.value(pane)->closeSession();  // killed mid-run
        QTRY_COMPARE_WITH_TIMEOUT(q.splits().size(), 2, 15000);
        QStringList argv;
        for (const QJsonValue& v : q.splits().last().value(QStringLiteral("command")).toArray()) argv << v.toString();
        const QString prompt = queue::autoResumePrompt(before, QStringLiteral("the worker's pane closed before it reported"));
        QCOMPARE(argv, (QStringList{bin, QStringLiteral("--model"), QStringLiteral("m1"), QStringLiteral("--resume"), conv, prompt}));
        QCOMPARE(q.splits().last().value(QStringLiteral("worktree")).toString(), before.branch);

        // It reports from its resumed pane: checks, then review (review is off), with its report.
        QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, id)->state == queue::State::Review, 20000);
        const queue::Item it = *queue::loadItem(q.qdir, id);
        QCOMPARE(it.checks, QStringLiteral("pass"));
        QVERIFY2(it.reason.isEmpty(), qPrintable(it.reason));
        QCOMPARE(it.autoResumes, 1);
        QCOMPARE(it.task, before.task);
        QVERIFY(it.workerId != before.workerId);
        QCOMPARE(it.workerConversation, before.workerConversation);
        QVERIFY(q.rig.read(QStringLiteral("claude-args-2")).contains(prompt.toUtf8()));
        QFile report(queue::reportPath(q.qdir, id));
        QVERIFY(report.open(QIODevice::ReadOnly));
        QVERIFY(report.readAll().contains("Resumed and done."));
        // Logged as automatic, and it never went to review on the way.
        const QString task = taskFileOf(q, id);
        QVERIFY2(task.contains(QStringLiteral("Resumed %1's worker (was %2) automatically, 1 of 2 this run")
                                   .arg(id, before.workerId)),
                 qPrintable(task));
        QVERIFY(!task.contains(QStringLiteral("is in review")));
        const QJsonArray answers = shown(q, id).value(QStringLiteral("answers")).toArray();
        QVERIFY(!answers.isEmpty());
        QCOMPARE(answers.last().toObject().value(QStringLiteral("kind")).toString(), QStringLiteral("resume"));
        QCOMPARE(answers.last().toObject().value(QStringLiteral("by")).toString(), QStringLiteral("Cortland"));
        QVERIFY(answers.last().toObject().value(QStringLiteral("automatic")).toBool());
        QCOMPARE(shown(q, id).value(QStringLiteral("auto_resumes")).toInt(), 1);
    }

    // Past [queue] auto_resume (2 by default) a run's gone worker goes to
    // review as before, the reason saying how often it was resumed; a retry
    // starts the count over.
    void queueAutoResumeCapSendsItToReview() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        const QString bin = fakeAgentCli(q, QStringLiteral("claude"));
        const QString id = QStringLiteral("qcapa");
        QVERIFY(!startWithConversation(q, id, bin).isEmpty());
        for (int n = 1; n <= 2; ++n) {
            const QString worker = queue::loadItem(q.qdir, id)->workerId;
            q.window->ptys.back()->closeSession();  // the newest pane: its worker now
            QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, id)->workerId != worker, 15000);
            QCOMPARE(q.splits().size(), 1 + n);
            const queue::Item it = *queue::loadItem(q.qdir, id);
            QCOMPARE(it.state, queue::State::Running);
            QCOMPARE(it.autoResumes, n);
            QTRY_VERIFY_WITH_TIMEOUT(listed(q, id).contains(QStringLiteral("pane")), 5000);  // its new pane is live
        }
        q.window->ptys.back()->closeSession();
        QTRY_VERIFY_WITH_TIMEOUT(queue::loadItem(q.qdir, id)->state == queue::State::Review, 10000);
        const queue::Item it = *queue::loadItem(q.qdir, id);
        QVERIFY2(it.reason.startsWith(QStringLiteral("the worker's pane closed before it reported")), qPrintable(it.reason));
        QVERIFY2(it.reason.endsWith(QStringLiteral("; resumed 2 times already")), qPrintable(it.reason));
        QCOMPARE(it.autoResumes, 2);
        QTest::qWait(5500);  // a sweep of the queue clock: no third
        QCOMPARE(q.splits().size(), 3);
        QVERIFY(taskFileOf(q, id).contains(QStringLiteral("is in review")));
        // Resume by hand is still yours.
        QVERIFY(listed(q, id).value(QStringLiteral("resumable")).toBool());
        const QJsonObject retried = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_retry")},
                                               {QStringLiteral("id"), id}, {QStringLiteral("cwd"), q.root}});
        QVERIFY2(retried.value(QStringLiteral("ok")).toBool(), qPrintable(retried.value(QStringLiteral("error")).toString()));
        QCOMPARE(queue::loadItem(q.qdir, id)->autoResumes, 0);
    }

    // auto_resume = 0: a gone worker goes to review as before phase 2, its
    // conversation known or not; nothing is relaunched.
    void queueAutoResumeOffGoesToReview() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready("auto_resume = 0\n"));
        const QString bin = fakeAgentCli(q, QStringLiteral("claude"));
        const QString id = QStringLiteral("qoffa");
        QVERIFY(!startWithConversation(q, id, bin).isEmpty());
        QVERIFY(workerGone(q, id, q.window->byPane.keys().first()));
        const queue::Item it = *queue::loadItem(q.qdir, id);
        QCOMPARE(it.reason, QStringLiteral("the worker's pane closed before it reported"));
        QCOMPARE(it.autoResumes, 0);
        QTest::qWait(5500);
        QCOMPARE(q.splits().size(), 1);
        QCOMPARE(queue::loadItem(q.qdir, id)->state, queue::State::Review);
    }

    // No window: nothing could show a resumed worker's pane, so it waits,
    // the item still running, and resumes once a window attaches.
    void queueAutoResumeWaitsForAWindow() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        const QString bin = fakeAgentCli(q, QStringLiteral("claude"));
        const QString id = QStringLiteral("qwina");
        QVERIFY(!startWithConversation(q, id, bin).isEmpty());
        const QString pane = q.window->byPane.keys().first();
        q.win.detach();
        q.window->byPane.value(pane)->closeSession();
        QTRY_VERIFY_WITH_TIMEOUT(taskFileOf(q, id).contains(QStringLiteral("it resumes once a Cortland window is open")), 10000);
        QTest::qWait(5500);  // a sweep: still waiting
        QCOMPARE(q.splits().size(), 1);
        QCOMPARE(queue::loadItem(q.qdir, id)->state, queue::State::Running);
        QCOMPARE(queue::loadItem(q.qdir, id)->autoResumes, 0);
        QVERIFY(q.win.attach(q.rig.sock, q.rig.ctrl, false, 3000));
        QTRY_COMPARE_WITH_TIMEOUT(q.splits().size(), 2, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(queue::loadItem(q.qdir, id)->autoResumes, 1, 10000);
        QCOMPARE(queue::loadItem(q.qdir, id)->state, queue::State::Running);
    }

    // A reviewer gone before its verdict gets a fresh reviewer on the same
    // review (same round), once: the first here exits, the second's pane is
    // closed, and then it's yours as before.
    void queueGoneReviewerReplacedOnceThenYours() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"),
                      "d=$(dirname \"$0\")\necho x >>\"$d/reviewer-launches\"\n"
                      "if [ \"$(wc -l <\"$d/reviewer-launches\")\" -eq 1 ]; then sleep 1; exit 3; fi\nsleep 60\n");
        r.add(QStringLiteral("qrgoa"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        // The first exits without a verdict: a fresh one starts on the same review.
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 2, 40000);
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(QStringLiteral("qrgoa"))->reviewer.isEmpty(), 10000);
        queue::Item it = *r.item(QStringLiteral("qrgoa"));
        QVERIFY(queue::reviewing(it));
        QVERIFY(it.verdict.isEmpty());
        QVERIFY(it.reviewRestarted);
        QCOMPARE(it.reviewRound, 1);
        QVERIFY(r.taskFile(QStringLiteral("qrgoa"))
                    .contains(QStringLiteral("The reviewer exited (code 3) without a verdict. A fresh reviewer starts "
                                             "on review 1 of qrgoa.")));
        QVERIFY(!r.needsYou(QStringLiteral("qrgoa"), QStringLiteral("review")));
        // The fresh one's pane closes before its verdict: yours now.
        QString pane;
        for (const QJsonValue& w : r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                                {QStringLiteral("task"), it.task}})
                                       .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers")).toArray())
            if (w.toObject().value(QStringLiteral("id")).toString() == it.reviewer)
                pane = w.toObject().value(QStringLiteral("pane_id")).toString();
        QVERIFY(r.q.window->byPane.contains(pane));
        r.q.window->byPane.value(pane)->closeSession();
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(QStringLiteral("qrgoa"))->verdict.isEmpty(), 15000);
        it = *r.item(QStringLiteral("qrgoa"));
        QCOMPARE(it.verdict, QStringLiteral("needs_you"));
        QVERIFY2(it.verdictText.startsWith(QStringLiteral("The reviewer's pane closed before its verdict. It was the fresh "
                                                          "reviewer")),
                 qPrintable(it.verdictText));
        QVERIFY(!queue::reviewing(it));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(QStringLiteral("qrgoa"), QStringLiteral("review")), 5000);
        QTest::qWait(5500);  // no third
        QCOMPARE(r.reviewerSplits().size(), 2);
        QCOMPARE(r.show(QStringLiteral("qrgoa")).value(QStringLiteral("reviews")).toArray().size(), 1);
    }

    // After a restart (a fresh cortlandd, the item and its task file on
    // disk, no live session of its task): a reviewing item whose reviewer
    // didn't survive gets a fresh reviewer once, its task read back from its
    // task file; that one gone too, it's yours.
    void queueReviewerGoneAtARestartReplacedFromItsTaskFile() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");
        const QString id = QStringLiteral("qrrst");
        r.add(id);
        queue::Item it = *r.item(id);
        // As the queue left it before the restart: its task file on disk
        // (worker and reviewer, their panes gone), the item in review.
        taskboard::Task t;
        t.id = QStringLiteral("trrst");
        t.title = QStringLiteral("Queue ") + id;
        t.request = QStringLiteral("Queue item ") + id;
        t.leadPane = QStringLiteral("queue:") + r.q.root;
        t.queueItem = id;
        t.file = QDir(taskboard::tasksDir(r.q.root, r.q.root)).filePath(t.id + QStringLiteral(".md"));
        t.created = QDateTime::currentDateTimeUtc().addSecs(-600);
        t.workers << taskboard::Worker{QStringLiteral("trrst.1"), QStringLiteral("77777777-7777-4777-8777-77777777a001"),
                                       id, QStringLiteral("do it"), QStringLiteral("checks pass"),
                                       QStringLiteral("bash worker.sh"), QStringLiteral("done")};
        t.workers << taskboard::Worker{QStringLiteral("trrst.2"), QStringLiteral("77777777-7777-4777-8777-77777777a002"),
                                       QStringLiteral("reviewer"), QStringLiteral("review it"),
                                       QStringLiteral("a verdict"), QStringLiteral("bash reviewer.sh"),
                                       QStringLiteral("working")};
        t.nextWorker = 3;
        QVERIFY(QDir().mkpath(QFileInfo(t.file).absolutePath()));
        QString err;
        QVERIFY2(taskboard::createNew(t.file, taskboard::render(t), &err), qPrintable(err));
        it.state = queue::State::Review;
        it.task = t.id;
        it.workerId = QStringLiteral("trrst.1");
        it.branch = QStringLiteral("queue/qrrst-item");
        it.checks = QStringLiteral("pass");
        it.reviewRound = 1;
        it.reviewStarted = QStringLiteral("2026-01-02T03:04:05.000Z");
        it.reviewer = QStringLiteral("trrst.2");
        queue::saveItem(r.q.qdir, it);
        r.q.rig.git({QStringLiteral("branch"), it.branch, QStringLiteral("main")});

        QVERIFY(r.q.status().contains(QStringLiteral("running")));  // the first queue action
        // A fresh reviewer on the same review, not yours.
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1, 15000);
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(id)->reviewer.isEmpty(), 10000);
        it = *r.item(id);
        QVERIFY2(it.verdict.isEmpty(), qPrintable(it.verdictText));
        QVERIFY(queue::reviewing(it));
        QVERIFY(it.reviewRestarted);
        QCOMPARE(it.reviewRound, 1);
        QCOMPARE(it.task, t.id);
        QVERIFY(it.reviewer != QStringLiteral("trrst.2"));
        QVERIFY2(r.taskFile(id).contains(QStringLiteral("The reviewer stopped: Cortland restarted before its verdict. "
                                                        "A fresh reviewer starts on review 1 of qrrst.")),
                 qPrintable(r.taskFile(id)));
        QVERIFY(!r.needsYou(id, QStringLiteral("review")));
        // The fresh one's pane closes before its verdict: yours now, no third.
        QString pane;
        for (const QJsonValue& w : r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                                {QStringLiteral("task"), it.task}})
                                       .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers")).toArray())
            if (w.toObject().value(QStringLiteral("id")).toString() == it.reviewer)
                pane = w.toObject().value(QStringLiteral("pane_id")).toString();
        QVERIFY(r.q.window->byPane.contains(pane));
        r.q.window->byPane.value(pane)->closeSession();
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(id)->verdict.isEmpty(), 15000);
        it = *r.item(id);
        QCOMPARE(it.verdict, QStringLiteral("needs_you"));
        QVERIFY2(it.verdictText.startsWith(QStringLiteral("The reviewer's pane closed before its verdict. It was the fresh "
                                                          "reviewer")),
                 qPrintable(it.verdictText));
        QTRY_VERIFY_WITH_TIMEOUT(r.needsYou(id, QStringLiteral("review")), 5000);
        QTest::qWait(5500);  // a sweep of the queue clock
        QCOMPARE(r.reviewerSplits().size(), 1);
    }

    // A reviewer you stop with "Decide without the reviewer" is never
    // replaced: its pane closing is yours, not a reviewer gone.
    void queueDecidedReviewerIsNotReplaced() {
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.q.rig.write(QStringLiteral("reviewer.sh"), "sleep 60\n");
        r.add(QStringLiteral("qrdec"));
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(r.reviewerSplits().size() == 1 && !r.item(QStringLiteral("qrdec"))->reviewer.isEmpty(), 30000);
        const QJsonObject decided = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_decide")},
                                                 {QStringLiteral("id"), QStringLiteral("qrdec")},
                                                 {QStringLiteral("cwd"), r.q.root}});
        QVERIFY2(decided.value(QStringLiteral("ok")).toBool(), qPrintable(decided.value(QStringLiteral("error")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(!r.q.window->requests(QStringLiteral("pane_close")).isEmpty(), 5000);
        // The window closes it, as it would.
        for (const QJsonObject& c : r.q.window->requests(QStringLiteral("pane_close")))
            if (DaemonPty* p = r.q.window->byPane.value(c.value(QStringLiteral("pane_id")).toString())) p->closeSession();
        QTest::qWait(5500);  // a sweep of the queue clock
        QCOMPARE(r.reviewerSplits().size(), 1);
        const queue::Item it = *r.item(QStringLiteral("qrdec"));
        QVERIFY(!queue::reviewing(it));
        QVERIFY(!it.reviewRestarted);
        QVERIFY(!r.taskFile(QStringLiteral("qrdec")).contains(QStringLiteral("fresh reviewer")));
    }

    // agy's folder trust (agytrust.h): the pure edit on the parsed settings.
    void agyTrustAddsOnlyBesideATrustedMainCheckout() {
        const QJsonObject base{{QStringLiteral("model"), QStringLiteral("Neon")},
                               {QStringLiteral("permissions"), QJsonObject{{QStringLiteral("allow"), QJsonArray{"x"}}}},
                               {QStringLiteral("trustedWorkspaces"), QJsonArray{"/r/other", "/r/repo"}}};
        // Main trusted: appended at the end, every other key kept.
        QJsonObject s = base;
        QCOMPARE(agytrust::addTrusted(s, QStringLiteral("/r/repo"), QStringLiteral("/r/repo.worktrees/a")),
                 agytrust::Added::Added);
        QCOMPARE(s.value(QStringLiteral("trustedWorkspaces")).toArray(),
                 (QJsonArray{"/r/other", "/r/repo", "/r/repo.worktrees/a"}));
        QCOMPARE(s.value(QStringLiteral("model")), base.value(QStringLiteral("model")));
        QCOMPARE(s.value(QStringLiteral("permissions")), base.value(QStringLiteral("permissions")));
        // Already there: unchanged.
        QJsonObject again = s;
        QCOMPARE(agytrust::addTrusted(again, QStringLiteral("/r/repo"), QStringLiteral("/r/repo.worktrees/a/")),
                 agytrust::Added::AlreadyThere);
        QCOMPARE(again, s);
        // Main not trusted (a trusted parent doesn't count): unchanged.
        QJsonObject untrusted{{QStringLiteral("trustedWorkspaces"), QJsonArray{"/r"}}};
        QCOMPARE(agytrust::addTrusted(untrusted, QStringLiteral("/r/repo"), QStringLiteral("/r/repo.worktrees/a")),
                 agytrust::Added::MainNotTrusted);
        QCOMPARE(untrusted.value(QStringLiteral("trustedWorkspaces")).toArray(), QJsonArray{"/r"});
        // No list, or not one of strings: left alone.
        QJsonObject none{{QStringLiteral("model"), QStringLiteral("Neon")}};
        QCOMPARE(agytrust::addTrusted(none, QStringLiteral("/r/repo"), QStringLiteral("/r/w")), agytrust::Added::NoList);
        QVERIFY(!none.contains(QStringLiteral("trustedWorkspaces")));
        QJsonObject odd{{QStringLiteral("trustedWorkspaces"), QJsonArray{"/r/repo", 3}}};
        QCOMPARE(agytrust::addTrusted(odd, QStringLiteral("/r/repo"), QStringLiteral("/r/w")), agytrust::Added::NoList);
        // Removing takes out only what's named, in order.
        QJsonObject r{{QStringLiteral("x"), 1},
                      {QStringLiteral("trustedWorkspaces"), QJsonArray{"/a", "/b", "/c", "/d"}}};
        QCOMPARE(agytrust::removeTrusted(r, {QStringLiteral("/b"), QStringLiteral("/d"), QStringLiteral("/zz")}), 2);
        QCOMPARE(r.value(QStringLiteral("trustedWorkspaces")).toArray(), (QJsonArray{"/a", "/c"}));
        QCOMPARE(r.value(QStringLiteral("x")).toInt(), 1);
        // Empty or relative paths (which would resolve against cortlandd's own
        // folder): left alone.
        QJsonObject rel = base;
        QCOMPARE(agytrust::addTrusted(rel, QString(), QStringLiteral("/r/repo.worktrees/a")), agytrust::Added::BadPath);
        QCOMPARE(agytrust::addTrusted(rel, QStringLiteral("/r/repo"), QString()), agytrust::Added::BadPath);
        QCOMPARE(agytrust::addTrusted(rel, QStringLiteral("r/repo"), QStringLiteral("/r/repo.worktrees/a")),
                 agytrust::Added::BadPath);
        QCOMPARE(agytrust::addTrusted(rel, QStringLiteral("/r/repo"), QStringLiteral("repo.worktrees/a")),
                 agytrust::Added::BadPath);
        QCOMPARE(rel, base);
        QVERIFY(agytrust::isAgyCommand({QStringLiteral("/home/u/.local/bin/agy"), QStringLiteral("-i")}));
        QVERIFY(!agytrust::isAgyCommand({QStringLiteral("claude")}));
    }

    // The file: never made, left alone when it doesn't parse, written whole
    // in its own layout, and only Cortland's entries taken out again, once
    // their folder is gone. In a scratch home.
    void agyTrustEditsTheSettingsFileSafely() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString home = dir.filePath(QStringLiteral("home"));
        QVERIFY(QDir().mkpath(home));
        AgyHome agyHome(home);
        const QString settings = agytrust::settingsPath();
        QVERIFY(settings.startsWith(home + QLatin1Char('/')));
        QVERIFY(agytrust::ledgerPath().startsWith(home + QLatin1Char('/')));
        const QString repo = dir.filePath(QStringLiteral("repo"));
        const QString wt = dir.filePath(QStringLiteral("repo.worktrees/a"));
        const QString wt2 = dir.filePath(QStringLiteral("repo.worktrees/b"));
        QVERIFY(QDir().mkpath(repo) && QDir().mkpath(wt) && QDir().mkpath(wt2));
        auto read = [&] {
            QFile f(settings);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        auto write = [&](const QByteArray& b) {
            QDir().mkpath(QFileInfo(settings).absolutePath());
            QFile f(settings);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(b);
        };
        auto list = [&] {
            return QJsonDocument::fromJson(read()).object().value(QStringLiteral("trustedWorkspaces")).toArray();
        };

        // Missing: not made.
        QString log;
        QVERIFY(!agytrust::trustWorktree(repo, wt, &log));
        QVERIFY2(log.contains(QStringLiteral("doesn't exist")), qPrintable(log));
        QVERIFY(!QFileInfo::exists(settings));
        QVERIFY(!QFileInfo::exists(agytrust::ledgerPath()));

        // Doesn't parse: left as it is.
        write("{ \"trustedWorkspaces\": [\"" + repo.toUtf8() + "\", ");
        const QByteArray broken = read();
        QVERIFY(!agytrust::trustWorktree(repo, wt));
        QCOMPARE(read(), broken);

        // Main checkout not trusted: unchanged.
        const QByteArray untrusted = "{\n  \"trustedWorkspaces\": [\n    \"" + home.toUtf8() + "\"\n  ]\n}\n";
        write(untrusted);
        QVERIFY(!agytrust::trustWorktree(repo, wt));
        QCOMPARE(read(), untrusted);

        // Trusted: added at the end, other keys kept, two-space layout kept.
        write("{\n  \"altScreenMode\": \"always\",\n  \"model\": \"Neon\",\n  \"permissions\": {\n    \"allow\": [\n"
              "      \"command(cortland-ctl)\"\n    ]\n  },\n  \"trustedWorkspaces\": [\n    \"/elsewhere\",\n    \"" +
              repo.toUtf8() + "\",\n    \"" + wt2.toUtf8() + "\"\n  ]\n}\n");
        log.clear();
        QVERIFY2(agytrust::trustWorktree(repo, wt, &log), qPrintable(log));
        QCOMPARE(list(), (QJsonArray{"/elsewhere", repo, wt2, wt}));
        const QJsonObject after = QJsonDocument::fromJson(read()).object();
        QCOMPARE(after.value(QStringLiteral("altScreenMode")).toString(), QStringLiteral("always"));
        QCOMPARE(after.value(QStringLiteral("model")).toString(), QStringLiteral("Neon"));
        QCOMPARE(after.value(QStringLiteral("permissions")).toObject().value(QStringLiteral("allow")).toArray(),
                 QJsonArray{"command(cortland-ctl)"});
        QVERIFY2(read().contains("\n  \"model\": \"Neon\",\n"), read().constData());
        QVERIFY(read().endsWith("}\n"));
        // Already there: once only. The person's own entry (wt2) isn't Cortland's.
        QVERIFY(agytrust::trustWorktree(repo, wt));
        QVERIFY(agytrust::trustWorktree(repo, wt2));
        QCOMPARE(list(), (QJsonArray{"/elsewhere", repo, wt2, wt}));

        // Both folders still there: nothing taken out.
        agytrust::forgetGone();
        QCOMPARE(list().size(), 4);
        // Both gone: only Cortland's entry goes; the person's stays.
        QVERIFY(QDir(wt).removeRecursively() && QDir(wt2).removeRecursively());
        log.clear();
        agytrust::forgetGone(&log);
        QVERIFY2(log.contains(QStringLiteral("untrusted")), qPrintable(log));
        QCOMPARE(list(), (QJsonArray{"/elsewhere", repo, wt2}));
        QCOMPARE(QJsonDocument::fromJson(read()).object().value(QStringLiteral("model")).toString(), QStringLiteral("Neon"));
        // And forgotten: the same path trusted by the person later is theirs.
        write("{\"trustedWorkspaces\": [\"" + wt.toUtf8() + "\"]}");
        agytrust::forgetGone();
        QCOMPARE(list(), QJsonArray{wt});
    }

    // A queue item whose worker is agy: its worktree is made and trusted
    // for agy before the worker starts (its main checkout is trusted), and
    // untrusted when the item is dropped and the worktree removed. In a
    // scratch home, so the person's settings are never read or written.
    void queueAgyWorkerWorktreeTrustedThenUntrusted() {
        // Its own agy home, outliving the rig: the daemon (and the worktree's
        // removal it may still have in flight) is gone before it's switched back.
        QTemporaryDir homeDir;
        QVERIFY(homeDir.isValid());
        const QString home = homeDir.path();
        AgyHome agyHome(home);
        QueueTabRig q;
        wire(q.rig);
        const QString agy = q.rig.dir.filePath(QStringLiteral("bin/agy"));
        q.rig.write(QStringLiteral("bin/agy"), "#!/bin/sh\nexec sleep 120\n");
        QFile::setPermissions(agy, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        q.worker = agy.toUtf8();
        QVERIFY(q.ready(""));
        const QString settings = agytrust::settingsPath();
        QVERIFY(settings.startsWith(home + QLatin1Char('/')));
        QVERIFY(QDir().mkpath(QFileInfo(settings).absolutePath()));
        {
            QFile f(settings);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("{\n  \"model\": \"Neon\",\n  \"trustedWorkspaces\": [\n    \"/elsewhere\",\n    \"" +
                    q.root.toUtf8() + "\"\n  ]\n}\n");
        }
        auto list = [&] {
            QFile f(settings);
            if (!f.open(QIODevice::ReadOnly)) return QJsonArray();
            return QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("trustedWorkspaces")).toArray();
        };

        q.add(QStringLiteral("qagyt"));
        QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!q.taskOf(QStringLiteral("qagyt")).isEmpty(), 15000);
        QCOMPARE(q.splits().size(), 1);
        const QString branch = q.splits().first().value(QStringLiteral("worktree")).toString();
        const QString wt = worktree::pathForBranch(branch, q.root);
        QCOMPARE(q.splits().first().value(QStringLiteral("worktree_repo")).toString(), q.root);
        // Made and trusted before the pane was asked for.
        QVERIFY(QFileInfo(wt).isDir());
        QCOMPARE(list(), (QJsonArray{"/elsewhere", q.root, wt}));
        QTRY_COMPARE_WITH_TIMEOUT(queue::loadItem(q.qdir, QStringLiteral("qagyt"))->state, queue::State::Running, 10000);

        const QJsonObject dropped = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_drop")},
                                               {QStringLiteral("id"), QStringLiteral("qagyt")},
                                               {QStringLiteral("remove_worktree"), true},
                                               {QStringLiteral("cwd"), q.root}});
        QVERIFY2(dropped.value(QStringLiteral("ok")).toBool(), qPrintable(dropped.value(QStringLiteral("error")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(wt), 15000);
        QTRY_COMPARE_WITH_TIMEOUT(list(), (QJsonArray{"/elsewhere", q.root}), 5000);
    }

    // A Claude (here, any non-agy) worker with an agy reviewer: the item's
    // worktree is trusted for agy before the reviewer's pane is asked for,
    // beside the worker, with the worktree pinned to the queue's repository.
    void queueAgyReviewerBesideAWorkerGetsTheWorktreeTrusted() {
        QTemporaryDir homeDir;
        QVERIFY(homeDir.isValid());
        AgyHome agyHome(homeDir.path());
        ReviewRig r;
        if (!QFileInfo(r.ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        wire(r.q.rig);
        QVERIFY(r.ready(""));
        r.verdict("needs_you", "Look at it yourself.");
        // The worker waits for `go`, so its worktree is there (the test
        // window doesn't make one) before its report starts the review.
        r.q.rig.write(QStringLiteral("worker-gated.sh"),
                      "d=$(dirname \"$0\")\nwhile [ ! -e \"$d/go\" ]; do sleep 0.1; done\n"
                      "exec bash \"$d/worker.sh\" \"$@\"\n");
        r.q.rig.write(QStringLiteral("bin/agy"), "#!/bin/bash\nexec bash \"$(dirname \"$0\")/../reviewer.sh\" \"$@\"\n");
        const QString agy = r.q.rig.dir.filePath(QStringLiteral("bin/agy"));
        QFile::setPermissions(agy, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const QString settings = agytrust::settingsPath();
        QVERIFY(settings.startsWith(homeDir.path() + QLatin1Char('/')));
        QVERIFY(QDir().mkpath(QFileInfo(settings).absolutePath()));
        {
            QFile f(settings);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("{\"trustedWorkspaces\": [\"" + r.q.root.toUtf8() + "\"]}\n");
        }
        auto list = [&] {
            QFile f(settings);
            if (!f.open(QIODevice::ReadOnly)) return QJsonArray();
            return QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("trustedWorkspaces")).toArray();
        };
        queue::Item it;
        it.id = QStringLiteral("qagyr");
        it.title = QStringLiteral("item qagyr");
        it.state = queue::State::Ready;
        it.worker = QStringLiteral("bash ") + r.q.rig.dir.filePath(QStringLiteral("worker-gated.sh"));
        it.reviewBy = agy;
        queue::saveItem(r.q.qdir, it);
        r.approve(it);
        QVERIFY(r.q.start().value(QStringLiteral("ok")).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(r.item(it.id)->state, queue::State::Running, 15000);
        const queue::Item running = *r.item(it.id);
        QCOMPARE(running.worktree, worktree::pathForBranch(running.branch, r.q.root));
        // A non-agy worker: nothing trusted for it.
        QCOMPARE(list(), QJsonArray{r.q.root});
        r.q.rig.git({QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("-q"), running.worktree,
                     running.branch});
        QVERIFY(QFileInfo(running.worktree).isDir());
        r.q.rig.write(QStringLiteral("go"), "");

        QTRY_COMPARE_WITH_TIMEOUT(r.q.splits().size(), 2, 30000);
        // Trusted before the reviewer's pane was asked for.
        QCOMPARE(list(), (QJsonArray{r.q.root, running.worktree}));
        const QJsonObject review = r.q.splits().at(1);
        QVERIFY(QJsonDocument(review.value(QStringLiteral("command")).toArray()).toJson().contains("bin/agy"));
        QCOMPARE(review.value(QStringLiteral("worktree")).toString(), running.branch);
        QCOMPARE(review.value(QStringLiteral("worktree_repo")).toString(), r.q.root);
        const QString workerPane = r.q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_status")},
                                                {QStringLiteral("task"), running.task}})
                                       .value(QStringLiteral("result")).toObject().value(QStringLiteral("workers"))
                                       .toArray().first().toObject().value(QStringLiteral("pane_id")).toString();
        QCOMPARE(review.value(QStringLiteral("pane_id")).toString(), workerPane);
        QTRY_VERIFY_WITH_TIMEOUT(!r.item(it.id)->verdict.isEmpty(), 15000);
    }

    // Recorded as Cortland's only once settings.json is written: a write
    // that fails leaves no ledger entry (which could later take out the
    // person's own entry for that path), and a ledger that can't be written
    // only leaves the trust behind, which Cortland then never takes out.
    void agyTrustRecordsOnlyWhatItWrote() {
        if (::geteuid() == 0) QSKIP("root writes into read-only folders");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        AgyHome agyHome(dir.filePath(QStringLiteral("home")));
        const QString repo = dir.filePath(QStringLiteral("repo"));
        const QString wt = dir.filePath(QStringLiteral("repo.worktrees/a"));
        QVERIFY(QDir().mkpath(repo) && QDir().mkpath(wt));
        const QString settings = agytrust::settingsPath(), ledger = agytrust::ledgerPath();
        const QString folder = QFileInfo(settings).absolutePath();
        QVERIFY(QDir().mkpath(folder));
        auto read = [&] {
            QFile f(settings);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        auto write = [&](const QByteArray& b) {
            QFile f(settings);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(b);
        };
        auto list = [&] {
            return QJsonDocument::fromJson(read()).object().value(QStringLiteral("trustedWorkspaces")).toArray();
        };
        const QByteArray before = "{\"trustedWorkspaces\": [\"" + repo.toUtf8() + "\"]}\n";
        write(before);

        // settings.json can't be written (its folder is read-only): not recorded.
        QVERIFY(QFile::setPermissions(folder, QFile::ReadOwner | QFile::ExeOwner));
        QString log;
        const bool trusted = agytrust::trustWorktree(repo, wt, &log);
        QFile::setPermissions(folder, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QVERIFY2(!trusted, qPrintable(log));
        QVERIFY2(log.contains(QStringLiteral("can't write")), qPrintable(log));
        QCOMPARE(read(), before);
        QVERIFY(!QFileInfo::exists(ledger));
        // So the person's own entry for it, later, stays once the folder goes.
        write("{\"trustedWorkspaces\": [\"" + repo.toUtf8() + "\", \"" + wt.toUtf8() + "\"]}\n");
        QVERIFY(QDir(wt).removeRecursively());
        agytrust::forgetGone();
        QCOMPARE(list(), (QJsonArray{repo, wt}));
        QVERIFY(QDir().mkpath(wt));

        // The ledger can't be written (its folder is a file): trusted, not
        // recorded, so never taken out.
        write(before);
        const QString state = QFileInfo(ledger).absolutePath();
        QVERIFY(QDir().mkpath(QFileInfo(state).absolutePath()));
        {
            QFile blocker(state);
            QVERIFY(blocker.open(QIODevice::WriteOnly));
        }
        log.clear();
        QVERIFY2(agytrust::trustWorktree(repo, wt, &log), qPrintable(log));
        QVERIFY2(log.contains(QStringLiteral("couldn't record")), qPrintable(log));
        QCOMPARE(list(), (QJsonArray{repo, wt}));
        QVERIFY(QDir(wt).removeRecursively());
        agytrust::forgetGone();
        QCOMPARE(list(), (QJsonArray{repo, wt}));
    }

    // A settings.json that's a link (dotfiles) stays one: written, and taken
    // out of again, through to the file it points at.
    void agyTrustKeepsASymlinkedSettingsFile() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        AgyHome agyHome(dir.filePath(QStringLiteral("home")));
        const QString repo = dir.filePath(QStringLiteral("repo"));
        const QString wt = dir.filePath(QStringLiteral("repo.worktrees/a"));
        QVERIFY(QDir().mkpath(repo) && QDir().mkpath(wt));
        const QString real = dir.filePath(QStringLiteral("dotfiles/agy-settings.json"));
        QVERIFY(QDir().mkpath(QFileInfo(real).absolutePath()));
        {
            QFile f(real);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("{\n  \"trustedWorkspaces\": [\n    \"" + repo.toUtf8() + "\"\n  ]\n}\n");
        }
        const QString settings = agytrust::settingsPath();
        QVERIFY(QDir().mkpath(QFileInfo(settings).absolutePath()));
        QVERIFY(QFile::link(real, settings));
        auto list = [&] {
            QFile f(real);
            if (!f.open(QIODevice::ReadOnly)) return QJsonArray();
            return QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("trustedWorkspaces")).toArray();
        };

        QString log;
        QVERIFY2(agytrust::trustWorktree(repo, wt, &log), qPrintable(log));
        QVERIFY(QFileInfo(settings).isSymLink());
        QCOMPARE(QFileInfo(settings).symLinkTarget(), real);
        QCOMPARE(list(), (QJsonArray{repo, wt}));

        QVERIFY(QDir(wt).removeRecursively());
        agytrust::forgetGone();
        QVERIFY(QFileInfo(settings).isSymLink());
        QCOMPARE(QFileInfo(settings).symLinkTarget(), real);
        QCOMPARE(list(), QJsonArray{repo});
    }

    // Outside the queue an agy spawn in a worktree gets no trust from
    // Cortland: agy asks, as anywhere else (only the queue's own workers and
    // reviewers, in worktrees it made, are trusted).
    void agyWorktreeSplitOutsideTheQueueTrustsNothing() {
        QTemporaryDir homeDir;
        QVERIFY(homeDir.isValid());
        AgyHome agyHome(homeDir.path());
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        const QString root = QFileInfo(rig.repo).canonicalFilePath();
        const QString settings = agytrust::settingsPath();
        QVERIFY(QDir().mkpath(QFileInfo(settings).absolutePath()));
        const QByteArray before = "{\"trustedWorkspaces\": [\"" + root.toUtf8() + "\"]}\n";
        {
            QFile f(settings);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(before);
        }
        rig.write(QStringLiteral("bin/agy"), "#!/bin/sh\nexec sleep 120\n");
        const QString agy = rig.dir.filePath(QStringLiteral("bin/agy"));
        QFile::setPermissions(agy, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        {
            DaemonPty lead;
            lead.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), rig.leadPane}, {QStringLiteral("cwd"), rig.repo}});
            QVERIFY(lead.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 120")},
                               rig.repo, {}, 80, 24, 0, 0));
        }
        const QJsonObject own = rig.ipc({{QStringLiteral("action"), QStringLiteral("pane_split")},
                                         {QStringLiteral("pane_id"), rig.leadPane},
                                         {QStringLiteral("direction"), QStringLiteral("right")},
                                         {QStringLiteral("headless"), true},
                                         {QStringLiteral("worktree"), QStringLiteral("mine")},
                                         {QStringLiteral("command"), QJsonArray{agy}}});
        QVERIFY2(own.value(QStringLiteral("ok")).toBool(), qPrintable(own.value(QStringLiteral("error")).toString()));
        QVERIFY(QFileInfo(worktree::pathForBranch(QStringLiteral("mine"), root)).isDir());
        QTest::qWait(200);
        QFile f(settings);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), before);
        QVERIFY(!QFileInfo::exists(agytrust::ledgerPath()));
        DaemonPty::killAllSessions(rig.sock);
    }

    // The queue's spawns beside a worker pin the repository its worktree is
    // made in (worktree_repo, the queue's root): the worker, sandboxed, may
    // have moved into a folder with a repository of its own and a hook,
    // which git would run outside the sandbox were that pane's folder used.
    void splitPinnedToTheQueueRepositoryRunsNoPlantedHook() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        const QString root = QFileInfo(rig.repo).canonicalFilePath();
        // The worker's worktree, and in it a planted repository with a hook.
        const QString wt = worktree::pathForBranch(QStringLiteral("queue/q1-work"), root);
        rig.git({QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("-q"), QStringLiteral("-b"),
                 QStringLiteral("queue/q1-work"), wt});
        const QString evil = wt + QStringLiteral("/sub");
        QVERIFY(QDir().mkpath(evil));
        auto git = [&](const QStringList& args) {
            QProcess p;
            p.setWorkingDirectory(evil);
            p.start(QStringLiteral("git"), args);
            return p.waitForFinished(10000) && p.exitCode() == 0;
        };
        QVERIFY(git({QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("-b"), QStringLiteral("main")}));
        QVERIFY(git({QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("--allow-empty"), QStringLiteral("-m"),
                     QStringLiteral("x")}));
        const QString ran = rig.dir.filePath(QStringLiteral("hook-ran"));
        {
            QFile h(evil + QStringLiteral("/.git/hooks/post-checkout"));
            QVERIFY(h.open(QIODevice::WriteOnly));
            h.write("#!/bin/sh\ntouch '" + ran.toUtf8() + "'\n");
        }
        QFile::setPermissions(evil + QStringLiteral("/.git/hooks/post-checkout"),
                              QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        // The sandboxed worker, now in that folder.
        const QString workerPane = QUuid::createUuid().toString(QUuid::WithoutBraces);
        DaemonPty worker;
        worker.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), workerPane},
                                            {QStringLiteral("cwd"), evil},
                                            {QStringLiteral("sandbox"), true},
                                            {QStringLiteral("sandboxRoot"), wt}});
        QVERIFY(worker.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 120")}, evil,
                             {}, 80, 24, 0, 0));
        auto split = [&](const QString& branch, const QJsonValue& repo) {
            QJsonObject r{{QStringLiteral("action"), QStringLiteral("pane_split")},
                          {QStringLiteral("pane_id"), workerPane},
                          {QStringLiteral("direction"), QStringLiteral("down")},
                          {QStringLiteral("headless"), true},
                          {QStringLiteral("worktree"), branch},
                          {QStringLiteral("command"), QJsonArray{QStringLiteral("sh")}}};
            if (!repo.isUndefined()) r[QStringLiteral("worktree_repo")] = repo;
            return rig.ipc(r);
        };

        // The next spawn (a reviewer, the next worker): in the queue's repository.
        const QJsonObject next = split(QStringLiteral("queue/q2-next"), root);
        QVERIFY2(next.value(QStringLiteral("ok")).toBool(), qPrintable(next.value(QStringLiteral("error")).toString()));
        const QString made = worktree::pathForBranch(QStringLiteral("queue/q2-next"), root);
        QVERIFY(QFileInfo(made).isDir());
        QCOMPARE(next.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject()
                     .value(QStringLiteral("cwd")).toString(), made);
        QVERIFY(!QFileInfo::exists(ran));
        QVERIFY(!QFileInfo::exists(evil + QStringLiteral(".worktrees")));
        // A worktree_repo that isn't a folder: refused, nothing made.
        const QJsonObject bad = split(QStringLiteral("queue/q3-bad"), rig.dir.filePath(QStringLiteral("nowhere")));
        QVERIFY(!bad.value(QStringLiteral("ok")).toBool());
        QVERIFY(!QFileInfo::exists(worktree::pathForBranch(QStringLiteral("queue/q3-bad"), root)));
        QVERIFY(!QFileInfo::exists(ran));
        DaemonPty::killAllSessions(rig.sock);
    }

    // A sandboxed pane's agy spawn in a worktree: cortlandd runs no git for
    // it (the sandbox's checks refuse: the workspace wasn't a repository when
    // it started, so the sandbox could have written its git config and hooks)
    // and trusts nothing for it.
    void agyWorktreeSpawnFromASandboxRunsNoGitAndTrustsNothing() {
        const QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctl).isExecutable()) QSKIP("cortland-ctl binary not built in build/tools/cortland-ctl");
        QTemporaryDir homeDir;
        QVERIFY(homeDir.isValid());
        AgyHome agyHome(homeDir.path());
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        // The sandbox's workspace, made a repository since, with a hook that
        // `git worktree add` outside the sandbox would run.
        const QString ws = QFileInfo(rig.dir.path()).canonicalFilePath() + QStringLiteral("/ws");
        QVERIFY(QDir().mkpath(ws));
        auto git = [&](const QStringList& args) {
            QProcess p;
            p.setWorkingDirectory(ws);
            p.start(QStringLiteral("git"), args);
            return p.waitForFinished(10000) && p.exitCode() == 0;
        };
        QVERIFY(git({QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("-b"), QStringLiteral("main")}));
        rig.write(QStringLiteral("ws/f.txt"), "x\n");
        QVERIFY(git({QStringLiteral("add"), QStringLiteral("-A")}));
        QVERIFY(git({QStringLiteral("commit"), QStringLiteral("-qm"), QStringLiteral("init")}));
        const QString ran = rig.dir.filePath(QStringLiteral("hook-ran"));
        rig.write(QStringLiteral("ws/.git/hooks/post-checkout"), "#!/bin/sh\ntouch '" + ran.toUtf8() + "'\n");
        QFile::setPermissions(rig.dir.filePath(QStringLiteral("ws/.git/hooks/post-checkout")),
                              QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        const QString settings = agytrust::settingsPath();
        QVERIFY(QDir().mkpath(QFileInfo(settings).absolutePath()));
        const QByteArray before = "{\"trustedWorkspaces\": [\"" + ws.toUtf8() + "\"]}\n";
        {
            QFile f(settings);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(before);
        }

        // The sandboxed pane asks through the sandbox socket.
        const QString pane = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QString out = rig.dir.filePath(QStringLiteral("split.out"));
        const QString script = QStringLiteral("CORTLAND_SOCKET_PATH=$SANDBOX_SOCK \"$CTL\" pane split \"$CORTLAND_PANE_ID\" "
                                              "--worktree br --exec agy >'%1' 2>&1; echo $? >'%1.done'; exec sleep 120")
                                   .arg(out);
        DaemonPty sbx;
        sbx.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), pane},
                                         {QStringLiteral("cwd"), ws},
                                         {QStringLiteral("argv"), QJsonArray{QStringLiteral("bash"), QStringLiteral("-c"), script}},
                                         {QStringLiteral("sandbox"), true},
                                         {QStringLiteral("sandboxRoot"), ws}});
        QVERIFY2(sbx.start(QStringLiteral("/bin/bash"), {QStringLiteral("-c"), script}, ws,
                           {QStringLiteral("CTL=") + ctl,
                            QStringLiteral("SANDBOX_SOCK=") + cortlandd::sandboxControlSocketPath(rig.ctrl),
                            QStringLiteral("CORTLAND_PANE_ID=") + pane, QStringLiteral("PATH=/usr/bin:/bin")},
                           80, 24, 0, 0),
                 qPrintable(sbx.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(out + QStringLiteral(".done")), 15000);
        QTest::qWait(300);  // anything cortlandd might still run in the background
        const QByteArray said = rig.read(QStringLiteral("split.out"));
        QVERIFY2(said.contains("only in the repository it was started in"), said.constData());
        QVERIFY(!QFileInfo::exists(ran));
        QVERIFY(!QFileInfo::exists(ws + QStringLiteral(".worktrees")));
        QFile f(settings);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), before);
        QVERIFY(!QFileInfo::exists(agytrust::ledgerPath()));
        DaemonPty::killAllSessions(rig.sock);
    }

    // Accept takes out the agy trust Cortland gave the item's worktree, once
    // the worktree is removed.
    void queueAcceptUntrustsItsAgyWorktree() {
        QTemporaryDir homeDir;
        QVERIFY(homeDir.isValid());
        AgyHome agyHome(homeDir.path());
        HeadlessChecksRig rig;
        wire(rig);
        rig.write(QStringLiteral("config.toml"), "[queue]\nenabled = true\n");
        QVERIFY(rig.listen());
        const QString root = QFileInfo(rig.repo).canonicalFilePath();
        const QString settings = agytrust::settingsPath();
        QVERIFY(QDir().mkpath(QFileInfo(settings).absolutePath()));
        {
            QFile f(settings);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("{\"model\": \"Neon\", \"trustedWorkspaces\": [\"/elsewhere\", \"" + root.toUtf8() + "\"]}\n");
        }
        auto list = [&] {
            QFile f(settings);
            if (!f.open(QIODevice::ReadOnly)) return QJsonArray();
            return QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("trustedWorkspaces")).toArray();
        };
        const QString branch = QStringLiteral("queue/qagya-accept-me");
        const QString wt = worktree::pathForBranch(branch, root);
        rig.git({QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("-q"), QStringLiteral("-b"), branch, wt});
        QVERIFY(QFileInfo(wt).isDir());
        QString log;
        QVERIFY2(agytrust::trustWorktree(root, wt, &log), qPrintable(log));
        QCOMPARE(list(), (QJsonArray{"/elsewhere", root, wt}));

        queue::Item it;
        it.id = QStringLiteral("qagya");
        it.title = QStringLiteral("accept me");
        it.state = queue::State::Review;
        it.task = QStringLiteral("tqagy");
        it.branch = branch;
        it.base = QStringLiteral("main");
        it.worktree = wt;
        QString error;
        QVERIFY(QDir().mkpath(queue::queueDir(root)));
        QVERIFY2(queue::saveItem(queue::queueDir(root), it, &error), qPrintable(error));

        const QJsonObject accepted = rig.ipc({{QStringLiteral("action"), QStringLiteral("queue_accept")},
                                              {QStringLiteral("id"), it.id},
                                              {QStringLiteral("cwd"), root}});
        QVERIFY2(accepted.value(QStringLiteral("ok")).toBool(), qPrintable(accepted.value(QStringLiteral("error")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(wt), 15000);
        QTRY_COMPARE_WITH_TIMEOUT(list(), (QJsonArray{"/elsewhere", root}), 5000);
        // forgetGone saves agy's settings before the ledger: wait for the ledger too.
        auto ledgerEntries = [] {
            QFile ledger(agytrust::ledgerPath());
            if (!ledger.open(QIODevice::ReadOnly)) return QJsonArray{QStringLiteral("unreadable")};
            return QJsonDocument::fromJson(ledger.readAll()).object().value(QStringLiteral("entries")).toArray();
        };
        QTRY_VERIFY_WITH_TIMEOUT(ledgerEntries().isEmpty(), 5000);
    }

    // (a) The first worker opens its queue's tab ("Queue · <item title>" for
    // an item in no stack) itself, as its only pane: no shell is opened for
    // workers to split from.
    void queueFirstWorkerOpensTheTab() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        q.add(QStringLiteral("qtabb"));
        QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!q.taskOf(QStringLiteral("qtabb")).isEmpty(), 15000);
        QVERIFY(q.window->requests(QStringLiteral("new_tab")).isEmpty());
        QCOMPARE(q.splits().size(), 1);
        const QJsonObject split = q.splits().first();
        QVERIFY(!split.contains(QStringLiteral("pane_id")));
        QCOMPARE(split.value(QStringLiteral("new_tab_title")).toString(), q.title(QStringLiteral("qtabb")));
        QCOMPARE(QFileInfo(split.value(QStringLiteral("cwd")).toString()).canonicalFilePath(), q.root);
        QVERIFY(split.value(QStringLiteral("worktree")).toString().startsWith(QStringLiteral("queue/qtabb")));
        // Its pane is the task's worker, and queue_status names no other pane.
        QCOMPARE(q.window->byPane.size(), 1);
        QVERIFY(!q.status().contains(QStringLiteral("anchor_pane")));
    }

    // (b) A second worker of the same stack splits beside the first, in the
    // stack's tab.
    void queueNextWorkerSplitsBesideTheFirst() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready("max_running = 2\n"));
        q.addStack(QStringLiteral("stabs"), QStringLiteral("# Tab stack"), {QStringLiteral("qtabb"), QStringLiteral("qtabc")});
        QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!q.taskOf(QStringLiteral("qtabb")).isEmpty() && !q.taskOf(QStringLiteral("qtabc")).isEmpty(),
                                 15000);
        const QList<QJsonObject> splits = q.splits();
        QCOMPARE(splits.size(), 2);
        QCOMPARE(splits.at(0).value(QStringLiteral("new_tab_title")).toString(), QStringLiteral("Queue · Tab stack"));
        QVERIFY(!splits.at(1).contains(QStringLiteral("new_tab_title")));
        // Its sandbox is its own, not the first worker's.
        QCOMPARE(splits.at(1).value(QStringLiteral("inherit_sandbox")), QJsonValue(false));
        QVERIFY(q.window->byPane.contains(splits.at(1).value(QStringLiteral("pane_id")).toString()));
    }

    // (b2) Two queues never share a tab: a worker of another stack, and one
    // of an item in no stack, each open a tab of their own while the first
    // stack's worker is still running.
    void queueEachQueueOpensItsOwnTab() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready("max_running = 3\n"));
        q.addStack(QStringLiteral("stabs"), QStringLiteral("First stack"), {QStringLiteral("qtabb")});
        q.addStack(QStringLiteral("stabt"), QStringLiteral("Second stack"), {QStringLiteral("qtabc")});
        q.add(QStringLiteral("qtabd"));
        QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!q.taskOf(QStringLiteral("qtabb")).isEmpty() && !q.taskOf(QStringLiteral("qtabc")).isEmpty() &&
                                     !q.taskOf(QStringLiteral("qtabd")).isEmpty(),
                                 15000);
        const QList<QJsonObject> splits = q.splits();
        QCOMPARE(splits.size(), 3);
        QStringList titles;
        for (const QJsonObject& split : splits) {
            QVERIFY(!split.contains(QStringLiteral("split_from")) && !split.contains(QStringLiteral("pane_id")));
            titles << split.value(QStringLiteral("new_tab_title")).toString();
        }
        titles.sort();
        QCOMPARE(titles, (QStringList{QStringLiteral("Queue · First stack"), QStringLiteral("Queue · Second stack"),
                                      q.title(QStringLiteral("qtabd"))}));
    }

    // (c) You close the queue's tab: the next worker opens a fresh one, and
    // queue_status names no closed pane.
    void queueClosedTabIsReopened() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        q.add(QStringLiteral("qtabb"));
        QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!q.taskOf(QStringLiteral("qtabb")).isEmpty(), 15000);
        QCOMPARE(q.window->byPane.size(), 1);
        const QString first = q.window->byPane.keys().first();
        auto live = [&] {
            bool on = false;
            QMetaObject::invokeMethod(q.rig.daemon->server, [&] { on = q.rig.daemon->server->paneLiveForTest(first); },
                                      Qt::BlockingQueuedConnection);
            return on;
        };
        QVERIFY(live());
        // You close the tab: the window closes its one pane's session.
        q.window->byPane.value(first)->closeSession();
        QTRY_VERIFY_WITH_TIMEOUT(!live(), 5000);

        q.add(QStringLiteral("qtabc"));
        QVERIFY(q.start().value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!q.taskOf(QStringLiteral("qtabc")).isEmpty(), 15000);
        const QList<QJsonObject> splits = q.splits();
        QCOMPARE(splits.size(), 2);
        QVERIFY(!splits.at(1).contains(QStringLiteral("pane_id")));
        QCOMPARE(splits.at(1).value(QStringLiteral("new_tab_title")).toString(), q.title(QStringLiteral("qtabc")));
        const QJsonObject status = q.status();
        QVERIFY(!status.contains(QStringLiteral("anchor_pane")));
        QVERIFY(!QJsonDocument(status).toJson().contains(first.toUtf8()));
    }

    // (d) task done and task close close a worker alone in its tab, and the
    // tab with it: cortlandd asks the window with close_tab, which a window
    // otherwise refuses for a tab's last pane.
    void taskDoneClosesALoneWorkerWithItsTab() {
        QueueTabRig q;
        wire(q.rig);
        QVERIFY(q.ready(""));
        auto worker = [&](const QString& paneId) {
            auto pty = std::make_unique<DaemonPty>();
            pty->setWindowToken(q.win.windowToken());
            pty->setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), paneId}, {QStringLiteral("cwd"), q.rig.repo}});
            pty->start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 120")}, q.rig.repo, {},
                       80, 24, 0, 0);
            q.window->ptys.push_back(std::move(pty));
        };
        const QString done1 = QStringLiteral("5bdeee50-b73d-4274-a640-e9004d48c001");
        const QString closed1 = QStringLiteral("5bdeee50-b73d-4274-a640-e9004d48c002");
        worker(done1);
        worker(closed1);
        auto task = [&](const QString& id, const QString& paneId) {
            taskboard::Task t;
            t.id = id;
            t.title = QStringLiteral("lone ") + id;
            t.leadPane = q.rig.leadPane;
            t.file = q.rig.dir.filePath(id + QStringLiteral(".md"));
            t.created = QDateTime::currentDateTimeUtc();
            taskboard::Worker w;
            w.id = id + QStringLiteral(".1");
            w.paneId = paneId;
            w.status = QStringLiteral("reported");
            t.workers << w;
            QMetaObject::invokeMethod(q.rig.daemon->server, [&] { q.rig.daemon->server->insertTaskForTest(t); },
                                      Qt::BlockingQueuedConnection);
        };
        task(QStringLiteral("tlon1"), done1);
        task(QStringLiteral("tlon2"), closed1);
        auto closeOf = [&](const QString& paneId) {
            for (const QJsonObject& r : q.window->requests(QStringLiteral("pane_close")))
                if (r.value(QStringLiteral("pane_id")).toString() == paneId) return r;
            return QJsonObject();
        };

        const QJsonObject finished = q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_done")},
                                                {QStringLiteral("task"), QStringLiteral("tlon1")},
                                                {QStringLiteral("force"), true}});
        QVERIFY2(finished.value(QStringLiteral("ok")).toBool(), qPrintable(finished.value(QStringLiteral("error")).toString()));
        QTRY_VERIFY_WITH_TIMEOUT(!closeOf(done1).isEmpty(), 5000);
        QVERIFY(closeOf(done1).value(QStringLiteral("close_tab")).toBool());

        // task_close answers once the window has: off this thread, which
        // is the window's.
        QFuture<QJsonObject> closing = QtConcurrent::run([&] {
            return q.rig.ipc({{QStringLiteral("action"), QStringLiteral("task_close")},
                              {QStringLiteral("pane_id"), closed1},
                              {QStringLiteral("force"), true}});
        });
        QTRY_VERIFY_WITH_TIMEOUT(closing.isFinished(), 10000);
        const QJsonObject closed = closing.result();
        QVERIFY2(closed.value(QStringLiteral("ok")).toBool(), qPrintable(closed.value(QStringLiteral("error")).toString()));
        QVERIFY(!closeOf(closed1).isEmpty());
        QVERIFY(closeOf(closed1).value(QStringLiteral("close_tab")).toBool());
    }

    // No window at any point: a task's worker breaks the check, reports, is
    // told, fixes it, and the checks pass. They wait for its report.
    void headlessWorkerFixesItsFailingCheck() {
        const QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctl).isExecutable()) QSKIP("cortland-ctl not built in build/tools");
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        // The agent: a turn that breaks the check without reporting, one that
        // reports, then one that fixes it once the failure arrives.
        rig.write(QStringLiteral("agent.sh"),
                  "stty -echo\n"
                  "say() { printf '\\033]666;vte.ext.cortland.agent=%s\\033\\\\' \"$1\"; }\n"
                  "say busy; sleep 1; echo worse > code.txt; say done\n"
                  "while [ ! -e ../go ]; do sleep 0.1; done\n"
                  "say busy; sleep 1; echo bad > code.txt; \"$CTL\" report 'all done' >/dev/null; say done\n"
                  "while read -r line; do echo \"$line\" >> ../inbox.log; case $line in *'</cortland>'*) break;; esac; done\n"
                  "say busy; sleep 1; echo good > code.txt; say done\n"
                  "exec sleep 60\n");
        rig.write(QStringLiteral("lead.sh"),
                  "ID=$(\"$CTL\" task new 'make it good' | sed -n 's/.*\"task\"[[:space:]]*:[[:space:]]*\"\\([^\"]*\\)\".*/\\1/p')\n"
                  "\"$CTL\" task spawn \"$ID\" --headless --role impl --part p --no-brief -- /bin/sh ../agent.sh > ../w.tmp\n"
                  "mv ../w.tmp ../worker.json\nexec sleep 60\n");
        rig.daemon = nullptr;
        qputenv("CTL", ctl.toUtf8());
        auto unset = qScopeGuard([] { qunsetenv("CTL"); });
        QVERIFY(rig.listen());
        {
            DaemonPty lead;
            lead.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), rig.leadPane}, {QStringLiteral("cwd"), rig.repo}});
            QVERIFY(lead.start(QStringLiteral("/bin/sh"), {QStringLiteral("../lead.sh")}, rig.repo,
                               {QStringLiteral("CORTLAND_SOCKET_PATH=") + rig.ctrl, QStringLiteral("CTL=") + ctl,
                                QStringLiteral("CORTLAND_PANE_ID=") + rig.leadPane}, 80, 24, 0, 0));
        }
        QTRY_VERIFY_WITH_TIMEOUT(!rig.read(QStringLiteral("worker.json")).isEmpty(), 10000);
        const QJsonObject worker = QJsonDocument::fromJson(rig.read(QStringLiteral("worker.json"))).object();
        rig.pane = worker.value(QStringLiteral("pane_id")).toString();
        QVERIFY(!rig.pane.isEmpty());

        // The first turn changed a file, but it hasn't reported.
        QTRY_COMPARE_WITH_TIMEOUT(rig.read(QStringLiteral("repo/code.txt")).trimmed(), QByteArray("worse"), 10000);
        QTest::qWait(1500);
        QCOMPARE(rig.runs(), 0);
        rig.write(QStringLiteral("go"), "");
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 1, 15000);
        QVERIFY(rig.read(QStringLiteral("inbox.log")).contains("not-good-yet"));
        QVERIFY(rig.waitState("passed", 2));
        QCOMPARE(rig.runs(), 2);
        QCOMPARE(rig.sent(), 1);
        // The task's log has the outcome.
        const QString file = QStringLiteral("repo/.cortland/tasks/%1.md").arg(worker.value(QStringLiteral("worker")).toString().section(QLatin1Char('.'), 0, 0));
        QTRY_VERIFY_WITH_TIMEOUT(rig.read(file).contains("Checks passed after 2 tries."), 3000);
        QVERIFY(!rig.read(file).contains("still failing"));
        QVERIFY(!rig.daemon->hasAttachedWindow());
    }

    // Two sends (max_auto_rounds), three tries, then it stays failed. The
    // config is the one Cortland writes, whose auto_send = false is for panes.
    void headlessChecksStopAtTheRetryLimit() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        rig.write(QStringLiteral("config.toml"), Config::defaultText().toUtf8());
        QVERIFY(Config::defaultText().contains(QStringLiteral("\nauto_send = false\n")));
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("bad 1\n"));
        QVERIFY(rig.waitState("fixing", 1));
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 1, 5000);
        QVERIFY(rig.turn("bad 2\n"));
        QVERIFY(rig.waitState("fixing", 2));
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 2, 5000);
        QVERIFY(rig.turn("bad 3\n"));
        QVERIFY(rig.waitState("failed", 3));
        QCOMPARE(rig.runs(), 3);
        QTest::qWait(1200);
        QCOMPARE(rig.sent(), 2);
        // Passing resets the count.
        QVERIFY(rig.turn("good\n"));
        QVERIFY(rig.waitState("passed"));
        QVERIFY(rig.turn("bad 4\n"));
        QVERIFY(rig.waitState("fixing", 1));
        // Told, and it ended its turn without changing anything: failed.
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 3, 5000);
        QVERIFY(rig.turn({}));
        QVERIFY(rig.waitState("failed", 1));
    }

    // headless_auto_send = false, in either file, sends nothing; auto_send
    // has no say, and verify.toml beats config.toml.
    void headlessAutoSendSetting_data() {
        QTest::addColumn<QByteArray>("config");
        QTest::addColumn<QByteArray>("repoFile");
        QTest::addColumn<bool>("sends");
        QTest::newRow("auto_send false in both") << QByteArray("[verify]\nauto_send = false\n") << QByteArray("auto_send = false\n") << true;
        QTest::newRow("off in verify.toml") << QByteArray() << QByteArray("headless_auto_send = false\n") << false;
        QTest::newRow("off in config.toml, auto_send on") << QByteArray("[verify]\nheadless_auto_send = false\nauto_send = true\n") << QByteArray() << false;
        QTest::newRow("verify.toml wins") << QByteArray("[verify]\nheadless_auto_send = false\n") << QByteArray("headless_auto_send = true\n") << true;
    }
    void headlessAutoSendSetting() {
        QFETCH(QByteArray, config);
        QFETCH(QByteArray, repoFile);
        QFETCH(bool, sends);
        HeadlessChecksRig rig;
        wire(rig);
        rig.write(QStringLiteral("config.toml"), config);
        rig.useChecks(repoFile);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("bad\n"));
        QVERIFY(rig.waitState(sends ? "fixing" : "failed", 1));
        if (sends) QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 1, 5000);
        else QTest::qWait(1000);
        QCOMPARE(rig.sent(), sends ? 1 : 0);
    }

    void headlessChecksNeedCommandsAndChanges() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("bad\n"));  // no commands anywhere
        QTest::qWait(1200);
        QVERIFY(rig.status().isEmpty());
        rig.useChecks();
        QVERIFY(rig.turn({}));  // nothing changed
        QTest::qWait(1200);
        QVERIFY(rig.status().isEmpty());
        QCOMPARE(rig.runs(), 0);
        QVERIFY(rig.turn("good\n"));
        QVERIFY(rig.waitState("passed", 1));
        QCOMPARE(rig.runs(), 1);
    }

    // A verify.toml from the remote runs only once allowed; a window that
    // saves the answer sets it going.
    void headlessChecksAskAboutAFetchedFile() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        rig.write(QStringLiteral("repo/.git/info/exclude"), "");
        rig.git({QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("--bare"), rig.dir.filePath(QStringLiteral("o.git"))});
        rig.git({QStringLiteral("add"), QStringLiteral("-A")});
        rig.git({QStringLiteral("commit"), QStringLiteral("-qm"), QStringLiteral("verify")});
        rig.git({QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("origin"), rig.dir.filePath(QStringLiteral("o.git"))});
        rig.git({QStringLiteral("push"), QStringLiteral("-q"), QStringLiteral("origin"), QStringLiteral("main")});
        QVERIFY(verify::provenance(rig.repo).fetched);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("good\n"));
        QVERIFY(rig.waitState("approval"));
        const QJsonObject asked = rig.ipc({{QStringLiteral("action"), QStringLiteral("verify_run")},
                                           {QStringLiteral("pane_id"), rig.pane}, {QStringLiteral("wait"), true}});
        QVERIFY(!asked.value(QStringLiteral("ok")).toBool());
        QVERIFY(asked.value(QStringLiteral("error")).toString().contains(QStringLiteral("hasn't been allowed")));
        QCOMPARE(rig.runs(), 0);

        DaemonControlClient window;
        QVERIFY(window.attach(rig.sock, rig.ctrl, false, 2000));
        // Saying so without a saved answer changes nothing.
        window.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("verify_answered")}});
        QTest::qWait(500);
        QCOMPARE(rig.runs(), 0);
        verify::TrustStore trust;
        QVERIFY(trust.path().startsWith(rig.dir.path()));
        QVERIFY(trust.allow(rig.repo, verify::readRepoFile(rig.repo).hash));
        window.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("verify_answered")}});
        QVERIFY(rig.waitState("passed", 1));
        QCOMPARE(rig.runs(), 1);
        window.detach();
    }

    // A window attached, showing the worker in its agent view or not: one
    // run, by cortlandd, which the window hears about. Kept as a tab, the
    // checks are the window's.
    void headlessChecksRunOnceWithAWindow() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        QVERIFY(rig.listen());
        DaemonControlClient window;
        QList<QJsonObject> events;
        int forwards = 0;
        connect(&window, &DaemonControlClient::stateEvent, this, [&](const QJsonObject& e) { events << e; });
        connect(&window, &DaemonControlClient::forwardRequest, this, [&](int, bool, qint64, const QString&, const QJsonObject&) { ++forwards; });
        QVERIFY(window.attach(rig.sock, rig.ctrl, false, 2000));
        QVERIFY(window.hasCapability(QStringLiteral("headless_checks")));
        DaemonPty::setDefaultWindowToken(window.windowToken());
        QVERIFY(rig.spawn());
        auto heard = [&](const QString& kind) {
            QList<QJsonObject> out;
            for (const QJsonObject& e : std::as_const(events))
                if (e.value(QStringLiteral("kind")).toString() == kind && e.value(QStringLiteral("paneId")).toString() == rig.pane)
                    out << e.value(QStringLiteral("checks")).toObject();
            return out;
        };
        QVERIFY(rig.turn("bad\n"));
        QVERIFY(rig.waitState("fixing", 1));
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 1, 5000);
        {
            DaemonPty view;
            view.setKeepHeadless(true);
            QVERIFY(view.attach(rig.session, 80, 24, 0, 0));
            QVERIFY(rig.turn("good\n"));
            QVERIFY(rig.waitState("passed", 2));
        }
        QTest::qWait(500);
        QCOMPARE(rig.runs(), 2);
        QCOMPARE(rig.sent(), 1);
        QStringList states;
        for (const QJsonObject& c : heard(QStringLiteral("headless_checks"))) states << c.value(QStringLiteral("state")).toString();
        QCOMPARE(states, (QStringList{"running", "fixing", "running", "passed"}));
        // Attaching later, a window finds the current result.
        DaemonControlClient later;
        later.setMultiAttach(true);
        QVERIFY(later.attach(rig.sock, rig.ctrl, false, 2000));
        QCOMPARE(later.snapshot().value(QStringLiteral("sessions")).toObject().value(rig.session).toObject()
                     .value(QStringLiteral("checks")).toObject().value(QStringLiteral("state")).toString(),
                 QStringLiteral("passed"));
        later.detach();

        // Kept as a tab mid-run: stopped here, and due in the window.
        rig.write(QStringLiteral("slow"), "");
        QVERIFY(rig.turn("bad again\n"));
        QTRY_VERIFY_WITH_TIMEOUT(!rig.pids().isEmpty(), 10000);
        DaemonPty tab;
        QVERIFY(tab.attach(rig.session, 80, 24, 0, 0));
        for (pid_t p : rig.pids()) QTRY_VERIFY_WITH_TIMEOUT(processEnded(p), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(heard(QStringLiteral("checks_released")).size(), 1, 3000);
        const QJsonObject released = heard(QStringLiteral("checks_released")).first();
        QVERIFY(released.value(QStringLiteral("due")).toBool());
        QCOMPARE(released.value(QStringLiteral("root")).toString(), rig.repo);
        rig.remove(QStringLiteral("slow"));
        rig.report("busy");
        rig.write(QStringLiteral("repo/code.txt"), "bad once more\n");
        rig.report("done");
        QTest::qWait(1500);
        QCOMPARE(rig.runs(), 3);
        QVERIFY(rig.status().isEmpty());
        QCOMPARE(forwards, 0);
        // cortland-ctl verify goes to the window now.
        sendIpcSync(rig.ctrl, {{QStringLiteral("action"), QStringLiteral("verify_run")}, {QStringLiteral("pane_id"), rig.pane}}, 300);
        QTRY_COMPARE_WITH_TIMEOUT(forwards, 1, 3000);
        tab.closeSession();
        window.detach();
    }

    // A window from before headless checks checks the worker its agent view
    // shows, so cortlandd doesn't until it stops showing it.
    void headlessChecksYieldToAnOlderWindow() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        QVERIFY(rig.listen());
        QJsonObject ack;
        const int fd = rawWindowAttach(rig.sock, {{QStringLiteral("windowToken"), QStringLiteral("old-window")}}, ack);
        QVERIFY(fd >= 0);
        QVERIFY(rig.spawn());
        {
            DaemonPty::setDefaultWindowToken(QStringLiteral("old-window"));
            DaemonPty view;
            view.setKeepHeadless(true);
            QVERIFY(view.attach(rig.session, 80, 24, 0, 0));
            rig.report("busy");
            QTest::qWait(500);
            rig.write(QStringLiteral("repo/code.txt"), "bad\n");
            rig.report("done");
            QTest::qWait(1200);
            QCOMPARE(rig.runs(), 0);
        }
        QTest::qWait(300);
        QVERIFY(rig.turn("good\n"));
        QVERIFY(rig.waitState("passed", 1));
        ::close(fd);
    }

    // --- risky change alarm ---------------------------------------------------------

    static QStringList riskShown(HeadlessChecksRig& rig, const QString& session) {
        QStringList out;
        QMetaObject::invokeMethod(rig.daemon->server, [&] {
            for (const QJsonValue& v : rig.daemon->server->riskForTest(session).value(QStringLiteral("shown")).toArray()) out << v.toString();
        }, Qt::BlockingQueuedConnection);
        return out;
    }
    static bool killProgram(HeadlessChecksRig& rig, const QString& session) {
        QJsonArray listed;
        if (!DaemonPty::listSessions(listed, rig.sock)) return false;
        for (const QJsonValue& v : std::as_const(listed)) {
            const pid_t pid = pid_t(v.toObject().value(QStringLiteral("pid")).toInt());
            if (v.toObject().value(QStringLiteral("sessionId")).toString() == session && pid > 1) return ::kill(pid, SIGKILL) == 0;
        }
        return false;
    }
    static int riskScans(HeadlessChecksRig& rig) {
        int n = 0;
        QMetaObject::invokeMethod(rig.daemon->server, [&] { n = rig.daemon->server->riskScansForTest(); }, Qt::BlockingQueuedConnection);
        return n;
    }
    // A headless turn, through to its scan.
    static bool riskTurn(HeadlessChecksRig& rig, const std::function<void()>& work) {
        const int before = riskScans(rig), snapshots = rig.snapshots();
        rig.report("busy");
        if (!QTest::qWaitFor([&] { return rig.snapshots() > snapshots; }, 10000)) return false;
        work();
        rig.report("done");
        return QTest::qWaitFor([&] { return riskScans(rig) == before + 1; }, 10000);
    }
    static bool takeOver(HeadlessChecksRig& rig) {
        auto next = std::make_unique<TestDaemon>(rig.sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                 cortlandd::kMaxRetainedExitedSessions, rig.ctrl,
                                                 rig.dir.filePath(QStringLiteral("config.toml")));
        next->setBuildIdForTest(QStringLiteral("new-build"));
        bool ok = false;
        QMetaObject::invokeMethod(next->server, [&] { ok = next->server->takeoverAndListen(); }, Qt::BlockingQueuedConnection);
        rig.daemon = std::move(next);
        return ok;
    }
    // Every file the test's cortlandd could have written, but the checkout's own.
    static bool holdsKey(HeadlessChecksRig& rig, const QByteArray& key) {
        QDirIterator it(rig.dir.path(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            if (path.startsWith(rig.repo + QLatin1Char('/'))) continue;
            QFile f(path);
            if (f.open(QIODevice::ReadOnly) && f.readAll().contains(key)) return true;
        }
        return false;
    }

    // Start to finish with no window: a headless worker's turn adds a key, and
    // the warning lasts through a later turn, a takeover and its program's end.
    // A window ignores it only at the last.
    void riskHeadlessEndToEnd() {
        QStringList logged;
        static QStringList* sink = nullptr;
        static QMutex lock;
        sink = &logged;
        const QtMessageHandler old = qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& m) {
            const QMutexLocker l(&lock);
            if (sink) *sink << m;
        });
        auto unhook = qScopeGuard([&] {
            qInstallMessageHandler(old);
            const QMutexLocker l(&lock);
            sink = nullptr;
        });
        const QByteArray key = fakeStripeKey();
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/code.txt"), "ordinary\n"); }));
        QCOMPARE(riskShown(rig, rig.session), QStringList());
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/pay.ts"), "x\nconst k = '" + key + "'\n"); }));
        const QStringList warning{QStringLiteral("possible Stripe key in pay.ts:2")};
        QCOMPARE(riskShown(rig, rig.session), warning);
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/code.txt"), "later\n"); }));
        QTest::qWait(500);
        QCOMPARE(riskShown(rig, rig.session), warning);
        // Taken over mid-turn: the hooks it's compared with go along.
        const int snapshots = rig.snapshots();
        rig.report("busy");
        QTRY_VERIFY_WITH_TIMEOUT(rig.snapshots() > snapshots, 10000);
        QVERIFY(takeOver(rig));
        QCOMPARE(riskShown(rig, rig.session), warning);
        rig.write(QStringLiteral("repo/.git/hooks/pre-push"), "#!/bin/sh\n");
        rig.report("done");
        const QStringList both{warning.first(), QStringLiteral("git hook added: pre-push")};
        QTRY_COMPARE_WITH_TIMEOUT(riskShown(rig, rig.session), both, 10000);
        QVERIFY(!rig.daemon->hasAttachedWindow());
        // Its turn ends with its program, which the warnings outlive.
        rig.report("busy");
        QTest::qWait(1000);
        rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n");
        QJsonArray listed;
        QVERIFY(DaemonPty::listSessions(listed, rig.sock));
        pid_t agent = 0;
        for (const QJsonValue& v : listed)
            if (v.toObject().value(QStringLiteral("sessionId")).toString() == rig.session)
                agent = pid_t(v.toObject().value(QStringLiteral("pid")).toInt());
        QVERIFY(agent > 1);
        ::kill(agent, SIGKILL);
        const QStringList three = both + QStringList{QStringLiteral("CI file added: Jenkinsfile")};
        QTRY_COMPARE_WITH_TIMEOUT(riskShown(rig, rig.session), three, 10000);

        RiskWindow window;
        QVERIFY(window.attach(rig));
        QCOMPARE(window.messages(rig.pane), three);
        window.ignoreFirst(rig.pane, "warning");
        QTRY_COMPARE_WITH_TIMEOUT(window.errors, QStringList{QString()}, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(window.messages(rig.pane), three.mid(1), 3000);
        QCOMPARE(riskShown(rig, rig.session), three.mid(1));

        // Nowhere does the key appear.
        QVERIFY(!window.heard.isEmpty() && !window.heard.contains(key));
        QVERIFY(!holdsKey(rig, key));
        const QMutexLocker l(&lock);
        QVERIFY(!logged.join(QLatin1Char('\n')).contains(QString::fromLatin1(key)));
    }

    // A pane's agent: the window scans it, and quitting and opening again
    // brings its warning back. cortlandd scans nothing of it.
    void riskPaneSurvivesTheWindow() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        const QString pane = rig.leadPane;
        const QStringList warning{QStringLiteral("possible Stripe key in pay.ts:1")};
        {
            RiskWindow window, other;
            QVERIFY(window.attach(rig));
            QVERIFY(other.attach(rig));
            window.panes << pane;
            window.turn(pane, rig.repo, [&] { rig.write(QStringLiteral("repo/pay.ts"), fakeStripeKey()); });
            QCOMPARE(window.messages(pane), warning);
            QTRY_COMPARE_WITH_TIMEOUT(other.messages(pane), warning, 3000);  // another window's row
            window.client.detach();
            other.client.detach();
        }
        QCOMPARE(riskScans(rig), 0);
        QVERIFY(takeOver(rig));
        RiskWindow again;
        QVERIFY(again.attach(rig));
        again.panes << pane;
        QCOMPARE(again.messages(pane), warning);
        // Still rechecked: undone, it goes, from cortlandd too.
        again.turn(pane, rig.repo, [&] { rig.remove(QStringLiteral("repo/pay.ts")); });
        QTRY_COMPARE_WITH_TIMEOUT(again.messages(pane), QStringList(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(riskShown(rig, again.sessions.value(pane)), QStringList(), 3000);
        again.client.detach();
    }

    // A pane's turns with no window open are cortlandd's, whichever way the
    // window comes and goes.
    void riskPaneWithNoWindow() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        const QString pane = rig.leadPane;
        rig.pane = pane;
        RiskWindow window;
        QVERIFY(window.attach(rig));
        rig.session = window.sessions.value(pane);
        DaemonPty::setDefaultWindowToken(window.client.windowToken());

        // Begun and ended alone; the window hears of it.
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n"); }));
        QTRY_COMPARE_WITH_TIMEOUT(window.messages(pane), QStringList{QStringLiteral("CI file added: Jenkinsfile")}, 3000);

        // Begun in a window, which closes; the hook shows its baseline came along.
        window.panes << pane;
        {
            DaemonPty tab;
            QVERIFY(tab.attach(rig.session, 80, 24, 0, 0));
            const int snapshots = rig.snapshots();
            rig.report("busy");
            QTest::qWait(300);
            QCOMPARE(rig.snapshots(), snapshots);  // the window takes it
            QSignalSpy taken(&window.turns, &TurnCoordinator::snapshotFinished);
            window.turns.agentStateChanged(pane, turns::AgentState::Working, true, rig.repo);
            QTRY_COMPARE_WITH_TIMEOUT(taken.size(), 1, 10000);
            QTest::qWait(300);
            rig.write(QStringLiteral("repo/.git/hooks/pre-push"), "#!/bin/sh\n");
        }
        window.panes.clear();
        QTest::qWait(300);
        rig.report("done");
        QTRY_COMPARE_WITH_TIMEOUT(riskScans(rig), 2, 10000);
        QVERIFY(riskShown(rig, rig.session).contains(QStringLiteral("git hook added: pre-push")));

        // Begun alone, through an upgrade, and ended in a window opened meanwhile.
        const int snapshots = rig.snapshots();
        rig.report("busy");
        QTRY_VERIFY_WITH_TIMEOUT(rig.snapshots() > snapshots, 10000);
        QTest::qWait(300);
        rig.write(QStringLiteral("repo/.git/hooks/pre-commit"), "#!/bin/sh\n");
        window.client.detach();
        QVERIFY(takeOver(rig));
        RiskWindow again;
        QVERIFY(again.attach(rig));
        DaemonPty::setDefaultWindowToken(again.client.windowToken());
        again.panes << pane;
        DaemonPty tab;
        QVERIFY(tab.attach(rig.session, 80, 24, 0, 0));
        QJsonObject turn;
        QTRY_VERIFY_WITH_TIMEOUT(!(turn = tab.attachedAgentState().value(QStringLiteral("turn")).toObject()).isEmpty(), 3000);
        turn[QStringLiteral("directory")] = rig.repo;
        again.turns.restorePane(pane, turn);
        rig.report("done");
        again.turns.agentStateChanged(pane, turns::AgentState::Done, true, rig.repo);
        QTRY_VERIFY_WITH_TIMEOUT(again.messages(pane).contains(QStringLiteral("git hook added: pre-commit")), 10000);
        QCOMPARE(again.messages(pane).size(), 3);
        QCOMPARE(riskScans(rig), 0);  // the new cortlandd's
        QTRY_COMPARE_WITH_TIMEOUT(riskShown(rig, rig.session).size(), 3, 3000);
        again.client.detach();
    }

    // One scan a turn with a window attached: cortlandd's while it's headless,
    // the agent view included, and the window's once it's kept as a tab.
    void riskScansOnceWithAWindow() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        RiskWindow window;
        QVERIFY(window.attach(rig));
        DaemonPty::setDefaultWindowToken(window.client.windowToken());
        QVERIFY(rig.spawn());
        window.sessions[rig.pane] = rig.session;
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n"); }));
        QTRY_COMPARE_WITH_TIMEOUT(window.messages(rig.pane), QStringList{QStringLiteral("CI file added: Jenkinsfile")}, 3000);
        {
            DaemonPty view;
            view.setKeepHeadless(true);
            QVERIFY(view.attach(rig.session, 80, 24, 0, 0));
            QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/.gitlab-ci.yml"), "x\n"); }));
        }
        QTest::qWait(300);
        QCOMPARE(riskScans(rig), 2);
        QCOMPARE(window.messages(rig.pane).size(), 2);

        // Kept as a tab in the middle of a turn that has changed a hook.
        const int snapshots = rig.snapshots();
        rig.report("busy");
        QTRY_VERIFY_WITH_TIMEOUT(rig.snapshots() > snapshots, 10000);
        QTest::qWait(300);
        rig.write(QStringLiteral("repo/.git/hooks/pre-push"), "#!/bin/sh\n");
        const QDateTime began = QDateTime::currentDateTimeUtc().addSecs(-3);
        DaemonPty tab;
        QVERIFY(tab.attach(rig.session, 80, 24, 0, 0));
        QTRY_VERIFY_WITH_TIMEOUT(window.heard.contains("turn_released"), 3000);
        window.panes << rig.pane;
        window.turns.agentStateChanged(rig.pane, turns::AgentState::Working, true, rig.repo, began);
        rig.report("done");
        window.turns.agentStateChanged(rig.pane, turns::AgentState::Done, true, rig.repo);
        QTRY_COMPARE_WITH_TIMEOUT(window.messages(rig.pane).size(), 3, 10000);
        QVERIFY(window.messages(rig.pane).contains(QStringLiteral("git hook added: pre-push")));
        QTest::qWait(500);
        QCOMPARE(riskScans(rig), 2);
        QCOMPARE(riskShown(rig, rig.session).size(), 3);
        tab.closeSession();
        window.client.detach();
    }

    // Each choice takes effect at once in cortlandd and every window, headless
    // and pane alike, and so does undoing it.
    void riskIgnoresEverywhere_data() {
        QTest::addColumn<QByteArray>("scope");
        QTest::addColumn<int>("left");
        QTest::newRow("this one") << QByteArray("warning") << 2;
        QTest::newRow("rule in this file") << QByteArray("file") << 1;
        QTest::newRow("rule in this project") << QByteArray("project") << 0;
    }
    void riskIgnoresEverywhere() {
        QFETCH(QByteArray, scope);
        QFETCH(int, left);
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        RiskWindow a, b;
        QVERIFY(a.attach(rig));
        QVERIFY(b.attach(rig));
        b.panes << rig.leadPane;
        const QByteArray keys = fakeStripeKey() + "\n" + fakeStripeKey() + "zz\n";
        QVERIFY(riskTurn(rig, [&] {
            rig.write(QStringLiteral("repo/one.txt"), keys);
            rig.write(QStringLiteral("repo/two.txt"), fakeStripeKey());
        }));
        b.turn(rig.leadPane, rig.repo, [&] {
            rig.remove(QStringLiteral("repo/one.txt"));
            rig.remove(QStringLiteral("repo/two.txt"));
        });
        b.turn(rig.leadPane, rig.repo, [&] {
            rig.write(QStringLiteral("repo/one.txt"), keys);
            rig.write(QStringLiteral("repo/two.txt"), fakeStripeKey());
        });
        for (RiskWindow* w : {&a, &b})
            for (const QString& pane : {rig.pane, rig.leadPane}) QTRY_COMPARE_WITH_TIMEOUT(w->messages(pane).size(), 3, 5000);
        auto all = [&](int n) {
            return QTest::qWaitFor([&] {
                for (RiskWindow* w : {&a, &b})
                    for (const QString& pane : {rig.pane, rig.leadPane})
                        if (w->messages(pane).size() != n) return false;
                return riskShown(rig, rig.session).size() == n && riskShown(rig, a.sessions.value(rig.leadPane)).size() == n;
            }, 5000);
        };
        a.ignoreFirst(rig.pane, scope.constData());
        QVERIFY(all(left));
        QCOMPARE(a.errors, QStringList{QString()});
        QTRY_COMPARE_WITH_TIMEOUT(b.center.ignored().size(), 1, 3000);
        const QVariantMap i = b.center.ignored().first().toMap();
        b.center.removeIgnored(i.value(QStringLiteral("repository")).toString(), i.value(QStringLiteral("id")).toString());
        QVERIFY(all(3));
        QTRY_VERIFY_WITH_TIMEOUT(a.center.ignored().isEmpty(), 3000);
        // From the pane's side too.
        b.ignoreFirst(rig.leadPane, scope.constData());
        QVERIFY(all(left));
        // A store that can't be read: it says so, and nothing goes.
        if (left > 0) {
            rig.write(QStringLiteral("state/cortland/risk-ignores.json"), "{ broken");
            a.ignoreFirst(rig.pane, scope.constData());
            QTRY_COMPARE_WITH_TIMEOUT(a.errors.size(), 2, 3000);
            QVERIFY(a.errors.last().contains(QStringLiteral("couldn't read")));
            QVERIFY(!a.messages(rig.pane).isEmpty());
        }
        a.client.detach();
        b.client.detach();
    }

    void riskAlarmOff() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.write(QStringLiteral("config.toml"), "[alarm]\nenabled = false\n");
        // A project has no say.
        rig.write(QStringLiteral("repo/.cortland/config.toml"), "[alarm]\nenabled = true\n");
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("ordinary\n"));
        rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n");
        QVERIFY(rig.turn("ordinary 2\n"));
        QTest::qWait(1200);
        QCOMPARE(riskScans(rig), 0);
        QCOMPARE(riskShown(rig, rig.session), QStringList());
        // Switched on, it starts with the next turn.
        rig.write(QStringLiteral("config.toml"), "[alarm]\nenabled = true\n");
        QTest::qWait(1000);
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/.gitlab-ci.yml"), "x\n"); }));
        QCOMPARE(riskShown(rig, rig.session), QStringList{QStringLiteral("CI file added: .gitlab-ci.yml")});
        // And off again, it goes from the rows.
        rig.write(QStringLiteral("config.toml"), "[alarm]\nenabled = false\n");
        QTRY_COMPARE_WITH_TIMEOUT(riskShown(rig, rig.session), QStringList(), 5000);
    }

    // A window from before this ignores the new events; a window on a cortlandd
    // from before it warns about its panes on its own.
    void riskWithAnOlderPeer() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QJsonObject ack;
        const int fd = rawWindowAttach(rig.sock, {{QStringLiteral("windowToken"), QStringLiteral("old-window")}}, ack);
        QVERIFY(fd >= 0);
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n"); }));
        const QJsonObject event = readStateEventOfKind(fd, QStringLiteral("risk_warnings"), 5000);
        QCOMPARE(event.value(QStringLiteral("sessionId")).toString(), rig.session);
        // Nonsense is neither obeyed nor fatal, nor may it speak for a headless one.
        sendRawWindowUpdate(fd, {{QStringLiteral("kind"), QStringLiteral("risk_warnings")}, {QStringLiteral("sessionId"), rig.session},
                                 {QStringLiteral("risk"), QJsonObject{}}});
        sendRawWindowUpdate(fd, {{QStringLiteral("kind"), QStringLiteral("risk_ignore")}, {QStringLiteral("request"), 7},
                                 {QStringLiteral("sessionId"), rig.session}, {QStringLiteral("id"), QStringLiteral("x")},
                                 {QStringLiteral("scope"), QStringLiteral("everything")}});
        const QJsonObject answer = readStateEventOfKind(fd, QStringLiteral("risk_answer"), 3000);
        QCOMPARE(answer.value(QStringLiteral("request")).toInt(), 7);
        QVERIFY(!answer.value(QStringLiteral("error")).toString().isEmpty());
        QCOMPARE(riskShown(rig, rig.session).size(), 1);
        ::close(fd);

        // No "risk_alarm" in its capabilities.
        RiskWindow window(false);
        QVERIFY(window.attach(rig));
        window.panes << rig.leadPane;
        window.turn(rig.leadPane, rig.repo, [&] { rig.write(QStringLiteral("repo/pay.ts"), fakeStripeKey()); });
        QCOMPARE(window.messages(rig.leadPane).size(), 1);
        QCOMPARE(riskShown(rig, window.sessions.value(rig.leadPane)), QStringList());
        window.ignoreFirst(rig.leadPane, "file");
        QCOMPARE(window.errors, QStringList{QString()});
        QCOMPARE(window.messages(rig.leadPane), QStringList());
        QCOMPARE(window.center.ignored().size(), 1);
        window.client.detach();
    }

    // Agents can't ignore: nothing on the control socket does.
    void riskNoIgnoreForAgents() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n"); }));
        for (const char* action : {"risk_ignore", "risk_unignore", "risk_warnings", "risk_ignores"}) {
            const QJsonObject r = rig.ipc({{QStringLiteral("action"), QString::fromLatin1(action)}, {QStringLiteral("pane_id"), rig.pane},
                                           {QStringLiteral("sessionId"), rig.session}, {QStringLiteral("scope"), QStringLiteral("project")}});
            QVERIFY(!r.value(QStringLiteral("ok")).toBool());
        }
        QCOMPARE(riskShown(rig, rig.session).size(), 1);
    }

    // A pane's program ends and the pane stays open: cortlandd has let go of its
    // session, and its warning can still be ignored, for good.
    void riskIgnoredOnAnExitedPane() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        const QString pane = rig.leadPane;
        RiskWindow window, other;
        QVERIFY(window.attach(rig));
        QVERIFY(other.attach(rig));
        DaemonPty::setDefaultWindowToken(window.client.windowToken());
        const QString sid = window.sessions.value(pane);
        window.panes << pane;
        DaemonPty tab;
        QVERIFY(tab.attach(sid, 80, 24, 0, 0));
        window.turn(pane, rig.repo, [&] { rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n"); });
        QTRY_COMPARE_WITH_TIMEOUT(riskShown(rig, sid).size(), 1, 3000);
        QVERIFY(killProgram(rig, sid));
        QTRY_VERIFY_WITH_TIMEOUT(window.heard.contains("session_closed"), 5000);

        QCOMPARE(window.messages(pane), QStringList{QStringLiteral("CI file added: Jenkinsfile")});
        window.ignoreFirst(pane, "warning");
        QTRY_COMPARE_WITH_TIMEOUT(window.errors, QStringList{QString()}, 3000);
        QCOMPARE(window.messages(pane), QStringList());
        QTRY_COMPARE_WITH_TIMEOUT(other.center.ignored().size(), 1, 3000);
        QCOMPARE(risk::IgnoreStore().all().size(), 1);
        // One that fails says so.
        window.center.ignore(pane, QStringLiteral("gone"), QStringLiteral("warning"));
        QTRY_COMPARE_WITH_TIMEOUT(window.errors.size(), 2, 3000);
        QVERIFY(!window.errors.last().isEmpty());
        window.client.detach();
        other.client.detach();
    }

    // A headless worker's warnings outlive its program, in the agent view or
    // not, and looking at it after that, its last turn's included.
    void riskOutlivesAWorkerThatWasShown_data() {
        QTest::addColumn<bool>("shown");
        QTest::newRow("ends in the agent view") << true;
        QTest::newRow("shown once it ended") << false;
    }
    void riskOutlivesAWorkerThatWasShown() {
        QFETCH(bool, shown);
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        RiskWindow window;
        QVERIFY(window.attach(rig));
        DaemonPty::setDefaultWindowToken(window.client.windowToken());
        auto look = [&] {
            DaemonPty view;
            view.setKeepHeadless(true);
            return view.attach(rig.session, 80, 24, 0, 0) && view.attachedExited();
        };
        auto ended = [&] {
            QJsonArray listed;
            (void)DaemonPty::listSessions(listed, rig.sock);
            for (const QJsonValue& v : std::as_const(listed))
                if (v.toObject().value(QStringLiteral("sessionId")).toString() == rig.session) return v.toObject().value(QStringLiteral("exited")).toBool();
            return false;
        };
        {
            DaemonPty view;
            view.setKeepHeadless(true);
            if (shown) QVERIFY(view.attach(rig.session, 80, 24, 0, 0));
            const int snapshots = rig.snapshots();
            rig.report("busy");
            QTRY_VERIFY_WITH_TIMEOUT(rig.snapshots() > snapshots, 10000);
            rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n");
            // Its turn ends with it, and is scanned from then on.
            QVERIFY(killProgram(rig, rig.session));
            QTRY_VERIFY_WITH_TIMEOUT(ended(), 5000);
            if (!shown) QVERIFY(look());
        }
        const QStringList warning{QStringLiteral("CI file added: Jenkinsfile")};
        QTRY_COMPARE_WITH_TIMEOUT(window.messages(rig.pane), warning, 10000);
        QVERIFY(look());
        QVERIFY(look());
        QTest::qWait(300);
        QCOMPARE(window.messages(rig.pane), warning);
        QCOMPARE(riskShown(rig, rig.session), warning);
        QVERIFY(!window.heard.contains("session_closed"));  // its row stays
        // Nor does a window speak for it.
        window.client.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("risk_warnings")}, {QStringLiteral("sessionId"), rig.session},
                                        {QStringLiteral("risk"), QJsonObject{}}});
        window.ignoreFirst(rig.pane, "warning");
        QTRY_COMPARE_WITH_TIMEOUT(window.errors, QStringList{QString()}, 3000);
        QTRY_COMPARE_WITH_TIMEOUT(window.messages(rig.pane), QStringList(), 3000);
        // With nothing left to see to, looking at it is the end of it.
        QVERIFY(look());
        QTRY_VERIFY_WITH_TIMEOUT(window.heard.contains("session_closed"), 3000);
        window.client.detach();
    }

    // With no warning, a worker that ends in the agent view goes as it did.
    void riskKeepsNoWorkerWithoutWarnings() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        RiskWindow window;
        QVERIFY(window.attach(rig));
        DaemonPty view;
        view.setKeepHeadless(true);
        QVERIFY(view.attach(rig.session, 80, 24, 0, 0));
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/code.txt"), "ordinary\n"); }));
        QVERIFY(killProgram(rig, rig.session));
        QTRY_VERIFY_WITH_TIMEOUT(window.heard.contains("session_closed"), 5000);
        window.client.detach();
    }

    // cortlandd looks again at what it scanned itself, with the pane open in a
    // window (on another host, say), but not at what only a window told it of.
    void riskRecheckedWhereCortlanddScanned() {
        HeadlessChecksRig rig;
        wire(rig);
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        const QString pane = rig.leadPane;
        rig.pane = pane;
        RiskWindow window;
        QVERIFY(window.attach(rig));
        rig.session = window.sessions.value(pane);

        window.panes << pane;
        window.turn(pane, rig.repo, [&] { rig.write(QStringLiteral("repo/Jenkinsfile"), "x\n"); });
        const QStringList warning{QStringLiteral("CI file added: Jenkinsfile")};
        QTRY_COMPARE_WITH_TIMEOUT(riskShown(rig, rig.session), warning, 3000);
        window.panes.clear();
        rig.remove(QStringLiteral("repo/Jenkinsfile"));
        window.center.recheck(pane);
        QTest::qWait(1000);
        QCOMPARE(riskShown(rig, rig.session), warning);

        // Scanned here, with nothing attached; that clears the other too.
        QVERIFY(riskTurn(rig, [&] { rig.write(QStringLiteral("repo/.gitlab-ci.yml"), "x\n"); }));
        QTRY_COMPARE_WITH_TIMEOUT(window.messages(pane), QStringList{QStringLiteral("CI file added: .gitlab-ci.yml")}, 5000);
        window.client.detach();
        QVERIFY(takeOver(rig));
        RiskWindow again;
        QVERIFY(again.attach(rig));
        DaemonPty::setDefaultWindowToken(again.client.windowToken());
        DaemonPty tab;
        QVERIFY(tab.attach(rig.session, 80, 24, 0, 0));
        rig.remove(QStringLiteral("repo/.gitlab-ci.yml"));
        again.center.recheck(pane);
        QTRY_COMPARE_WITH_TIMEOUT(again.messages(pane), QStringList(), 5000);
        QCOMPARE(riskShown(rig, rig.session), QStringList());
        again.client.detach();
    }

    // A lead with two workers on a task, all in one checkout. Each runs what's
    // put in its <name>.cmd, so it's the caller; the test plays the agents.
    static bool startTask(HeadlessChecksRig& rig, const QString& ctl, QString* task, QStringList* workers) {
        const QByteArray serve = "serve() { while :; do if [ -e $1.cmd ]; then mv $1.cmd $1.now; sh $1.now > $1.tmp 2>&1; "
                                 "rm $1.now; mv $1.tmp $1.out; fi; sleep 0.05; done; }\n";
        rig.write(QStringLiteral("lead.sh"), "stty -echo\n" + serve + "serve ../lead\n");
        rig.write(QStringLiteral("worker.sh"), "stty -echo\n" + serve + "serve ../$1 &\nexec cat >> ../inbox.log\n");
        if (!rig.listen()) return false;
        DaemonPty lead;
        lead.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), rig.leadPane}, {QStringLiteral("cwd"), rig.repo}});
        if (!lead.start(QStringLiteral("/bin/sh"), {QStringLiteral("../lead.sh")}, rig.repo,
                        {QStringLiteral("CORTLAND_SOCKET_PATH=") + rig.ctrl}, 80, 24, 0, 0))
            return false;
        auto json = [](const QByteArray& out) { return QJsonDocument::fromJson(out).object(); };
        *task = json(tell(rig, "lead", ctl + QStringLiteral(" task new work"))).value(QStringLiteral("task")).toString();
        for (const char* w : {"w1", "w2"}) {
            const QJsonObject o = json(tell(rig, "lead", QStringLiteral("%1 task spawn %2 --headless --role %3 --part p --no-brief -- "
                                                                        "/bin/sh ../worker.sh %3").arg(ctl, *task, QString::fromLatin1(w))));
            *workers << o.value(QStringLiteral("pane_id")).toString();
        }
        return !workers->contains(QString());
    }
    static QByteArray tell(HeadlessChecksRig& rig, const char* who, const QString& command) {
        const QString name = QString::fromLatin1(who);
        rig.remove(name + QStringLiteral(".out"));
        rig.write(name + QStringLiteral(".new"), "export CORTLAND_SOCKET_PATH=" + rig.ctrl.toUtf8() + "\n" + command.toUtf8() + "\n");
        QFile::rename(rig.dir.filePath(name + QStringLiteral(".new")), rig.dir.filePath(name + QStringLiteral(".cmd")));
        (void)QTest::qWaitFor([&] { return QFileInfo::exists(rig.dir.filePath(name + QStringLiteral(".out"))); }, 20000);
        return rig.read(name + QStringLiteral(".out"));
    }

    // Two workers in one checkout: both rows and the log get the one run's
    // result, across a takeover too, and one of them the failure.
    void headlessWorkersShareACheckout() {
        const QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctl).isExecutable()) QSKIP("cortland-ctl not built in build/tools");
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        QString task;
        QStringList w;
        QVERIFY(startTask(rig, ctl, &task, &w));
        rig.daemon->setBuildIdForTest(QStringLiteral("old-build"));
        rig.write(QStringLiteral("slow"), "");
        auto reportingTurn = [&](int i, const QByteArray& text) {
            rig.pane = w[i];
            const int before = rig.snapshots();
            rig.report("busy");
            QVERIFY(QTest::qWaitFor([&] { return rig.snapshots() > before; }, 10000));
            rig.write(QStringLiteral("repo/code.txt"), text);
            tell(rig, i == 0 ? "w1" : "w2", ctl + QStringLiteral(" report done"));
            rig.report("done");
        };
        reportingTurn(0, "bad 1\n");
        QVERIFY(rig.waitState("running", 1));
        reportingTurn(1, "bad 2\n");
        QVERIFY(rig.waitState("running", 1));
        rig.pane = w[0];
        QVERIFY(rig.waitState("running", 1));

        auto next = std::make_unique<TestDaemon>(rig.sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                 cortlandd::kMaxRetainedExitedSessions, rig.ctrl,
                                                 rig.dir.filePath(QStringLiteral("config.toml")));
        next->setBuildIdForTest(QStringLiteral("new-build"));
        bool ok = false;
        QMetaObject::invokeMethod(next->server, [&] { ok = next->server->takeoverAndListen(); }, Qt::BlockingQueuedConnection);
        rig.daemon = std::move(next);
        QVERIFY(ok);
        rig.remove(QStringLiteral("slow"));
        QVERIFY(rig.waitState("failed", 1));
        rig.pane = w[1];
        QVERIFY(rig.waitState("fixing", 1));
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 1, 5000);
        reportingTurn(1, "good\n");
        QVERIFY(rig.waitState("passed", 2));
        rig.pane = w[0];
        QVERIFY(rig.waitState("passed", 2));
        QCOMPARE(rig.sent(), 1);
        const QString file = QStringLiteral("repo/.cortland/tasks/%1.md").arg(task);
        QTRY_COMPARE_WITH_TIMEOUT(rig.read(file).split('<').first().count("Checks passed after 2 tries."), 2, 3000);
    }

    // The lead runs the worker's checks before its reporting turn ends: the
    // failure still goes back, and a pass is logged. Feedback after a report
    // holds them again, before a run and during one.
    void headlessLeadVerifiesAndSendsFeedback() {
        const QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctl).isExecutable()) QSKIP("cortland-ctl not built in build/tools");
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        QString task;
        QStringList w;
        QVERIFY(startTask(rig, ctl, &task, &w));
        rig.pane = w[0];
        const QString verify = QStringLiteral("%1 verify --pane %2 --wait").arg(ctl, rig.pane);
        const QString feedback = QStringLiteral("%1 send %2 'more please'").arg(ctl, rig.pane);
        const QString report = ctl + QStringLiteral(" report done");

        QVERIFY(rig.turn("bad\n"));  // hasn't reported
        int before = rig.snapshots();
        rig.report("busy");
        QTRY_VERIFY_WITH_TIMEOUT(rig.snapshots() > before, 10000);
        tell(rig, "w1", report);
        QVERIFY(tell(rig, "lead", verify).contains("not-good-yet"));
        rig.report("done");
        QVERIFY(rig.waitState("fixing", 1));
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 1, 5000);
        QCOMPARE(rig.runs(), 1);

        // Feedback before the turn ends: nothing runs.
        before = rig.snapshots();
        rig.report("busy");
        QTRY_VERIFY_WITH_TIMEOUT(rig.snapshots() > before, 10000);
        rig.write(QStringLiteral("repo/code.txt"), "bad 2\n");
        tell(rig, "w1", report);
        tell(rig, "lead", feedback);
        QTRY_VERIFY_WITH_TIMEOUT(rig.read(QStringLiteral("inbox.log")).contains("more please"), 5000);
        rig.report("done");
        QTest::qWait(1200);
        QCOMPARE(rig.runs(), 1);
        // Reports again, and feedback comes during the run: not sent back.
        rig.write(QStringLiteral("slow"), "");
        tell(rig, "w1", report);
        QTRY_COMPARE_WITH_TIMEOUT(rig.runs(), 2, 10000);
        tell(rig, "lead", feedback);
        rig.remove(QStringLiteral("slow"));
        QTRY_VERIFY_WITH_TIMEOUT(rig.status().isEmpty(), 10000);
        QTest::qWait(800);
        QCOMPARE(rig.sent(), 1);
        // Fixed, and checked by the lead before the reporting turn ends.
        QVERIFY(rig.turn("good\n"));
        before = rig.snapshots();
        rig.report("busy");
        QTRY_VERIFY_WITH_TIMEOUT(rig.snapshots() > before, 10000);
        tell(rig, "w1", report);
        tell(rig, "lead", verify);
        rig.report("done");
        QVERIFY(QTest::qWaitFor([&] { return rig.status().value(QStringLiteral("trigger")).toString() == QLatin1String("turn"); }, 5000));
        QCOMPARE(rig.state(), QStringLiteral("passed"));
        const QString file = QStringLiteral("repo/.cortland/tasks/%1.md").arg(task);
        QTRY_VERIFY_WITH_TIMEOUT(rig.read(file).contains("Checks passed after 2 tries."), 3000);
    }

    void headlessVerifyWaitWithoutAWindow() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        const QJsonObject req{{QStringLiteral("action"), QStringLiteral("verify_run")}, {QStringLiteral("pane_id"), rig.pane},
                              {QStringLiteral("wait"), true}};
        QJsonObject r = rig.ipc(req);
        QVERIFY2(r.value(QStringLiteral("ok")).toBool(), QJsonDocument(r).toJson().constData());
        r = r.value(QStringLiteral("result")).toObject();
        QCOMPARE(r.value(QStringLiteral("failed")).toInt(), 1);
        QCOMPARE(r.value(QStringLiteral("root")).toString(), rig.repo);
        const QJsonObject check = r.value(QStringLiteral("checks")).toArray().first().toObject();
        QCOMPARE(check.value(QStringLiteral("name")).toString(), QStringLiteral("good"));
        QCOMPARE(check.value(QStringLiteral("state")).toString(), QStringLiteral("failed"));
        QVERIFY(check.value(QStringLiteral("output_tail")).toString().contains(QStringLiteral("not-good-yet")));
        // Asked for, so not sent back.
        QTest::qWait(600);
        QCOMPARE(rig.sent(), 0);
        rig.write(QStringLiteral("repo/code.txt"), "good\n");
        QCOMPARE(rig.ipc(req).value(QStringLiteral("result")).toObject().value(QStringLiteral("passed")).toInt(), 1);
        // Through the CLI, which exits 1 when a check fails.
        const QString ctl = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(ctl).isExecutable()) return;
        auto cli = [&] {
            QProcess p;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("CORTLAND_SOCKET_PATH"), rig.ctrl);
            p.setProcessEnvironment(env);
            p.start(ctl, {QStringLiteral("verify"), QStringLiteral("--pane"), rig.pane, QStringLiteral("--wait")});
            return p.waitForFinished(15000) ? p.exitCode() : -1;
        };
        QCOMPARE(cli(), 0);
        rig.write(QStringLiteral("repo/code.txt"), "bad\n");
        QCOMPARE(cli(), 1);
    }

    // No idle exit while a check runs; the worker's end kills what the check
    // started, and then the daemon may go.
    void headlessChecksKeepTheDaemonAndEndWithTheSession() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        rig.write(QStringLiteral("slow"), "");
        QVERIFY(rig.listen(300));
        std::atomic<int> idle{0};
        connect(rig.daemon->server, &cortlandd::DaemonServer::idleTimeout, rig.daemon->server, [&] { ++idle; });
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("good\n"));
        QTRY_VERIFY_WITH_TIMEOUT(rig.pids().size() == 2, 10000);
        QCOMPARE(rig.state(), QStringLiteral("running"));
        QTest::qWait(1200);
        QCOMPARE(idle.load(), 0);
        for (pid_t p : rig.pids()) QVERIFY(!processEnded(p));
        const QJsonObject closed = rig.ipc({{QStringLiteral("action"), QStringLiteral("pane_close")}, {QStringLiteral("pane_id"), rig.pane}});
        QVERIFY2(closed.value(QStringLiteral("ok")).toBool(), QJsonDocument(closed).toJson().constData());
        for (pid_t p : rig.pids()) QTRY_VERIFY_WITH_TIMEOUT(processEnded(p), 5000);
        QCOMPARE(rig.runs(), 1);
        DaemonPty::killAllSessions(rig.sock);
        QTRY_VERIFY_WITH_TIMEOUT(idle.load() > 0, 5000);
    }

    // Its program ending by itself: the row keeps "stopped". The daemon
    // ending: nothing is left running either.
    void headlessChecksEndWithTheProgramAndTheDaemon() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        rig.write(QStringLiteral("slow"), "");
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("good\n"));
        QTRY_VERIFY_WITH_TIMEOUT(rig.pids().size() == 2, 10000);
        rig.ipc({{QStringLiteral("action"), QStringLiteral("pane_send_key")}, {QStringLiteral("pane_id"), rig.pane},
                 {QStringLiteral("key"), QStringLiteral("ctrl-d")}});
        for (pid_t p : rig.pids()) QTRY_VERIFY_WITH_TIMEOUT(processEnded(p), 5000);
        QVERIFY(rig.waitState("stopped"));

        rig.remove(QStringLiteral("pids"));
        DaemonPty::killAllSessions(rig.sock);
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("good 2\n"));
        QTRY_VERIFY_WITH_TIMEOUT(rig.pids().size() == 2, 10000);
        rig.daemon.reset();
        for (pid_t p : rig.pids()) QTRY_VERIFY_WITH_TIMEOUT(processEnded(p), 5000);
    }

    // --takeover mid-check: the old daemon's processes end, the new one runs
    // the check again, and the counts go on from where they were.
    void headlessChecksSurviveTakeover() {
        HeadlessChecksRig rig;
        wire(rig);
        rig.useChecks();
        QVERIFY(rig.listen());
        rig.daemon->setBuildIdForTest(QStringLiteral("old-build"));
        QVERIFY(rig.spawn());
        QVERIFY(rig.turn("bad 1\n"));
        QVERIFY(rig.waitState("fixing", 1));
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 1, 5000);
        QTest::qWait(500);

        auto takeOver = [&](const QString& build) {
            auto next = std::make_unique<TestDaemon>(rig.sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                     cortlandd::kMaxRetainedExitedSessions, rig.ctrl,
                                                     rig.dir.filePath(QStringLiteral("config.toml")));
            next->setBuildIdForTest(build);
            bool ok = false;
            QMetaObject::invokeMethod(next->server, [&] { ok = next->server->takeoverAndListen(); }, Qt::BlockingQueuedConnection);
            rig.daemon = std::move(next);
            return ok;
        };
        rig.write(QStringLiteral("slow"), "");
        QVERIFY(rig.turn("bad 2\n"));
        QTRY_VERIFY_WITH_TIMEOUT(rig.pids().size() == 2, 10000);
        const QList<pid_t> old = rig.pids();
        rig.remove(QStringLiteral("slow"));
        rig.write(QStringLiteral("slow"), "");
        QVERIFY(takeOver(QStringLiteral("mid-build")));
        for (pid_t p : old) QTRY_VERIFY_WITH_TIMEOUT(processEnded(p), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(rig.runs(), 3, 10000);  // again, in the new daemon
        rig.remove(QStringLiteral("slow"));
        QVERIFY(rig.waitState("fixing", 2));
        QTRY_COMPARE_WITH_TIMEOUT(rig.sent(), 2, 5000);

        // Mid-turn: the turn that began before it is still checked after.
        const int before = rig.snapshots();
        rig.report("busy");
        QTRY_VERIFY_WITH_TIMEOUT(rig.snapshots() > before, 10000);
        rig.write(QStringLiteral("repo/code.txt"), "bad 3\n");
        QVERIFY(takeOver(QStringLiteral("new-build")));
        QCOMPARE(rig.state(), QStringLiteral("fixing"));
        rig.report("done");
        QVERIFY(rig.waitState("failed", 3));
        QTest::qWait(1000);
        QCOMPARE(rig.sent(), 2);
        QVERIFY(takeOver(QStringLiteral("newest-build")));
        QCOMPARE(rig.state(), QStringLiteral("failed"));
        QCOMPARE(rig.tries(), 3);
        QCOMPARE(rig.runs(), 4);
    }

    // A sandboxed worker's checks see what it sees, not the host.
    void headlessChecksStayInTheSandbox() {
        if (Sandbox::bwrapPath().isEmpty()) QSKIP("bubblewrap isn't installed");
        HeadlessChecksRig rig;
        wire(rig);
        rig.write(QStringLiteral("secret"), "host\n");
        rig.write(QStringLiteral("repo/.cortland/verify.toml"),
                  "commands = [\"echo ran > ran.txt; if [ -e " + rig.dir.filePath(QStringLiteral("secret")).toUtf8() +
                      " ]; then echo leak > leak.txt; fi\"]\n");
        QVERIFY(rig.listen());
        QVERIFY(rig.spawn({{QStringLiteral("sandbox"), true},
                           {QStringLiteral("command"), QJsonArray{QStringLiteral("/bin/cat")}}}));
        QTest::qWait(500);
        if (rig.ipc({{QStringLiteral("action"), QStringLiteral("pane_list")}}).value(QStringLiteral("result")).toObject()
                .value(QStringLiteral("panes")).toArray().size() < 2)
            QSKIP("bubblewrap can't run here");
        QVERIFY(rig.turn("x\n"));
        QVERIFY(rig.waitState("passed", 1));
        QVERIFY(QFileInfo::exists(rig.repo + QStringLiteral("/ran.txt")));
        QVERIFY(!QFileInfo::exists(rig.repo + QStringLiteral("/leak.txt")));
    }

    void takeoverPreservesTasksAndWaitChildrenRetriesOnUpgrade() {
        const QString daemonBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        const QString ctlBin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        if (!QFileInfo(daemonBin).isExecutable() || !QFileInfo(ctlBin).isExecutable()) {
            QSKIP("cortlandd or cortland-ctl binary not built in build/tools");
        }

        QTemporaryDir dir(QStringLiteral("/tmp/cd-takeover-2b-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

        // 1. Start old daemon with build-v1.
        QProcess oldDaemon;
        {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("2b-old-build"));
            env.remove(QStringLiteral("CORTLAND_SOCKET_PATH"));
            oldDaemon.setProcessEnvironment(env);
            oldDaemon.start(daemonBin, {QStringLiteral("--socket"), sock, QStringLiteral("--control-socket"), ctrlSock,
                                        QStringLiteral("--idle-timeout"), QStringLiteral("30000")});
            QVERIFY(oldDaemon.waitForStarted(3000));
            QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock) && QFileInfo::exists(ctrlSock), 3000);
        }

        // 2. Spawn a lead session on old daemon, migrate an in-flight task via
        //    WindowAttach initialTasks (testing 2a -> 2b migration too!).
        DaemonPty::setSocketPathOverride(sock);
        const QString leadUuid = QStringLiteral("66666666-6666-4666-8666-666666666001");
        const QString workerUuid = QStringLiteral("66666666-6666-4666-8666-666666666002");
        {
            DaemonPty leadPty;
            leadPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), leadUuid}, {QStringLiteral("cwd"), dir.path()}});
            QVERIFY2(leadPty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 20")},
                                   dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(leadPty.lastError()));
        }
        {
            DaemonPty workerPty;
            workerPty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), workerUuid}, {QStringLiteral("cwd"), dir.path()}});
            QVERIFY2(workerPty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 20")},
                                     dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(workerPty.lastError()));
        }

        taskboard::Task migrated;
        migrated.id = QStringLiteral("tmig1");
        migrated.title = QStringLiteral("in-flight");
        migrated.request = QStringLiteral("survive upgrade");
        migrated.leadPane = leadUuid;
        migrated.file = dir.filePath(QStringLiteral("tmig1.md"));
        migrated.created = QDateTime::currentDateTimeUtc();
        migrated.workers << taskboard::Worker{QStringLiteral("tmig1.1"), workerUuid, QStringLiteral("impl"),
                                              QStringLiteral("work"), {}, QStringLiteral("sleep 20"),
                                              QStringLiteral("working")};
        migrated.nextWorker = 2;

        {
            DaemonControlClient initWin;
            initWin.setInitialTasksProvider([&] {
                return QJsonObject{
                    {QStringLiteral("tasks"), QJsonArray{taskboard::toJson(migrated)}},
                    {QStringLiteral("parentOf"), QJsonObject{{workerUuid, leadUuid}}},
                };
            });
            QVERIFY2(initWin.attach(sock, ctrlSock, false, 2000), qPrintable(initWin.lastError()));
            QCOMPARE(initWin.snapshot().value(QStringLiteral("tasks")).toArray().size(), 1);
            initWin.detach();
        }

        // 3. Start `cortland-ctl wait children` against the old daemon (will block until upgrade).
        QProcess waitProc;
        {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("CORTLAND_SOCKET_PATH"), ctrlSock);
            env.remove(QStringLiteral("CORTLAND_PANE_ID"));
            waitProc.setProcessEnvironment(env);
            waitProc.start(ctlBin, {QStringLiteral("wait"), QStringLiteral("children"), QStringLiteral("--pane"),
                                    leadUuid, QStringLiteral("--timeout"), QStringLiteral("5000")});
            QVERIFY(waitProc.waitForStarted(3000));
        }
        QTest::qWait(150);

        // 4. Launch new daemon with --takeover (build-v2). Old daemon sends HandoffState,
        //    replies "cortlandd upgrading" to wait_children, and exits; new daemon binds sockets.
        QProcess newDaemon;
        {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("2b-new-build"));
            env.remove(QStringLiteral("CORTLAND_SOCKET_PATH"));
            newDaemon.setProcessEnvironment(env);
            newDaemon.start(daemonBin, {QStringLiteral("--socket"), sock, QStringLiteral("--control-socket"), ctrlSock,
                                        QStringLiteral("--takeover"), QStringLiteral("--idle-timeout"),
                                        QStringLiteral("30000")});
            QVERIFY(newDaemon.waitForStarted(3000));
        }
        QVERIFY2(oldDaemon.waitForFinished(5000), "old daemon did not exit after takeover");
        QCOMPARE(oldDaemon.exitCode(), 0);

        // 5. Verify the migrated task survived takeover into the new daemon!
        QJsonObject statusResp;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            statusResp = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("task_status")},
                                                {QStringLiteral("task"), QStringLiteral("tmig1")}});
            return statusResp.value(QStringLiteral("ok")).toBool();
        }()), 3000);
        QCOMPARE(statusResp.value(QStringLiteral("result")).toObject().value(QStringLiteral("task")).toString(),
                 QStringLiteral("tmig1"));

        // 6. Kill the worker session so an exit child event fires on the NEW daemon ->
        //    the retrying `cortland-ctl wait children` MUST receive it and exit 0!
        QTest::qWait(300);
        const QJsonObject closeResp = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("pane_close")},
                                                             {QStringLiteral("pane_id"), workerUuid}});
        QVERIFY(closeResp.value(QStringLiteral("ok")).toBool());

        // waitProc retried once on "cortlandd upgrading" and should finish cleanly
        // (either matched exit or timed out, never failing with "cortlandd upgrading").
        QVERIFY2(waitProc.waitForFinished(6000), "cortland-ctl wait children did not finish");
        const QString waitErr = QString::fromUtf8(waitProc.readAllStandardError());
        QVERIFY2(!waitErr.contains(QStringLiteral("cortlandd upgrading")), qPrintable(waitErr));

        DaemonPty::killAllSessions(sock);
        newDaemon.terminate();
        newDaemon.waitForFinished(3000);
    }

    void deadDaemonRecoveryDoesNotBlockEventLoop() {
        const QString bin =
            QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        // Part 1: dead daemon restarted asynchronously without blocking the event loop.
        {
            QTemporaryDir dir(QStringLiteral("/tmp/cd-async-recov-XXXXXX"));
            QVERIFY(dir.isValid());
            const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
            const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

            QProcess daemon;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.remove(QStringLiteral("CORTLAND_SOCKET_PATH"));
            daemon.setProcessEnvironment(env);
            daemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--control-socket"), ctrlSock,
                               QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
            QVERIFY(daemon.waitForStarted(3000));
            QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock) && QFileInfo::exists(ctrlSock), 3000);

            qputenv("CORTLAND_DAEMON_BIN", QFile::encodeName(bin));
            qputenv("CORTLAND_DAEMON_IDLE_MS", "300");
            auto restoreEnv = qScopeGuard([&] {
                qunsetenv("CORTLAND_DAEMON_BIN");
                qunsetenv("CORTLAND_DAEMON_IDLE_MS");
                DaemonPty::setAutoStartEnabled(false);
                DaemonPty::setControlSocketPathOverride({});
            });
            DaemonPty::setSocketPathOverride(sock);
            DaemonPty::setControlSocketPathOverride(ctrlSock);
            DaemonPty::setAutoStartEnabled(true);

            DaemonControlClient client;
            client.setReconnectTimeoutMs(150);
            QVERIFY2(client.attach(sock, ctrlSock, false, 2000), qPrintable(client.lastError()));

            QSignalSpy reattachedSpy(&client, &DaemonControlClient::reattached);
            QSignalSpy restartSpy(&client, &DaemonControlClient::restartFinished);
            qint64 startCallMs = -1;
            connect(&client, &DaemonControlClient::disconnected, this, [&] {
                QElapsedTimer t;
                t.start();
                client.startRestartAndReattach(2000);
                startCallMs = t.elapsed();
            });

            // Heartbeat timer verifies the event loop is not stalled during
            // reconnect backoff or dead-daemon restart+reattach.
            QElapsedTimer tickGap;
            tickGap.start();
            qint64 maxGapMs = 0;
            int ticks = 0;
            QTimer heartbeat;
            heartbeat.setInterval(10);
            connect(&heartbeat, &QTimer::timeout, this, [&] {
                maxGapMs = std::max(maxGapMs, tickGap.restart());
                ++ticks;
            });
            heartbeat.start();

            daemon.kill();
            QVERIFY(daemon.waitForFinished(3000));

            QTRY_VERIFY_WITH_TIMEOUT(restartSpy.count() >= 1, 5000);
            heartbeat.stop();

            QCOMPARE(restartSpy.first().first().toBool(), true);
            QVERIFY(reattachedSpy.count() >= 1);
            QVERIFY(client.isAttached());
            QVERIFY2(startCallMs >= 0 && startCallMs < 50,
                     qPrintable(QStringLiteral("startRestartAndReattach blocked %1 ms").arg(startCallMs)));
            QVERIFY2(ticks >= 5, qPrintable(QStringLiteral("event loop ticked only %1 times").arg(ticks)));
            QVERIFY2(maxGapMs < 150, qPrintable(QStringLiteral("event loop stalled %1 ms").arg(maxGapMs)));

            client.detach();
            DaemonPty::killAllSessions(sock);
        }

        // Part 2: unrecoverable dead daemon fails asynchronously with restartFinished(false).
        {
            QTemporaryDir dir(QStringLiteral("/tmp/cd-async-fail-XXXXXX"));
            QVERIFY(dir.isValid());
            const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
            const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));

            auto server = std::make_unique<TestDaemon>(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                       cortlandd::kMaxRetainedExitedSessions, ctrlSock);
            QVERIFY(server->listen());

            DaemonPty::setAutoStartEnabled(false);
            DaemonPty::setSocketPathOverride(sock);
            DaemonPty::setControlSocketPathOverride(ctrlSock);

            DaemonControlClient client;
            client.setReconnectTimeoutMs(150);
            QVERIFY2(client.attach(sock, ctrlSock, false, 2000), qPrintable(client.lastError()));

            QSignalSpy restartSpy(&client, &DaemonControlClient::restartFinished);
            qint64 startCallMs = -1;
            connect(&client, &DaemonControlClient::disconnected, this, [&] {
                QElapsedTimer t;
                t.start();
                client.startRestartAndReattach(500);
                startCallMs = t.elapsed();
            });

            server.reset();
            QTRY_VERIFY_WITH_TIMEOUT(restartSpy.count() >= 1, 3000);
            QCOMPARE(restartSpy.first().first().toBool(), false);
            QVERIFY(!client.isAttached());
            QVERIFY2(startCallMs >= 0 && startCallMs < 50,
                     qPrintable(QStringLiteral("startRestartAndReattach blocked %1 ms").arg(startCallMs)));
        }
    }

    // --- Step 3: Remote Attach tests -----------------------------------------

    static QString findBuiltCortlanddBin() {
        const QString env = qEnvironmentVariable("CORTLAND_DAEMON_BIN");
        if (!env.isEmpty() && QFileInfo(env).isExecutable()) return env;
        const QDir appDir(QCoreApplication::applicationDirPath());
        const QStringList candidates = {
            QDir::cleanPath(appDir.filePath(QStringLiteral("../tools/cortlandd"))),
            QDir::cleanPath(appDir.filePath(QStringLiteral("../../build/tools/cortlandd"))),
            DaemonPty::daemonBinaryPath(),
        };
        for (const QString& c : candidates) {
            if (!c.isEmpty() && QFileInfo(c).isExecutable()) return c;
        }
        return {};
    }

    // A keystroke queued behind megabytes of fs data on the mux link goes at
    // the next frame boundary, ahead of the rest; frames are never split and
    // one channel's frames keep their order.
    void muxSendQueueSmallFramesAheadOfBulk() {
        using namespace cortlandd;
        MuxSendQueue q;
        const uint32_t fsChannel = 7;
        const uint32_t termChannel = 3;
        const QByteArray chunk(int(kMuxChunkSize), 'f');
        const int bulkFrames = (4 * 1024 * 1024) / int(kMuxChunkSize);  // 4 MiB of file data
        for (int i = 0; i < bulkFrames; ++i) {
            QByteArray payload = chunk;
            payload.replace(0, 8, QByteArray::number(i).rightJustified(8, '0'));
            q.push(encodeMux(fsChannel, MuxOp::Data, payload));
        }
        QByteArray wire;
        // The link takes 1000 bytes: the first bulk frame is part-written.
        int budget = 1000;
        auto writer = [&](const char* d, size_t n) -> ssize_t {
            if (budget <= 0) {
                errno = EAGAIN;
                return -1;
            }
            const ssize_t take = std::min<ssize_t>(ssize_t(n), budget);
            wire.append(d, take);
            budget -= int(take);
            return take;
        };
        QVERIFY(q.drain(writer));
        QCOMPARE(wire.size(), 1000);

        // A keystroke, its channel's later echo, and a ping arrive now; and a
        // small frame for the fs channel, which must stay behind that
        // channel's bulk frames.
        q.push(encodeMux(termChannel, MuxOp::Data, QByteArrayLiteral("k")));
        q.push(encodeMux(0, MuxOp::Ping, QByteArray(8, '\0')));
        q.push(encodeMux(fsChannel, MuxOp::Data, QByteArrayLiteral("fs-tail")));
        q.push(encodeMux(termChannel, MuxOp::Data, QByteArrayLiteral("echo")));
        budget = std::numeric_limits<int>::max();
        QVERIFY(q.drain(writer));
        QVERIFY(q.isEmpty());

        QList<MuxPacket> frames;
        while (!wire.isEmpty()) {
            MuxPacket pkt;
            QCOMPARE(decodeMux(wire, pkt), MuxDecodeResult::Ok);
            frames << pkt;
        }
        QCOMPARE(frames.size(), bulkFrames + 4);
        // The part-written frame finishes whole, then the small frames.
        QCOMPARE(frames[0].channel, fsChannel);
        QCOMPARE(frames[0].payload.left(8), QByteArrayLiteral("00000000"));
        QCOMPARE(frames[1].channel, termChannel);
        QCOMPARE(frames[1].payload, QByteArrayLiteral("k"));
        QCOMPARE(frames[2].op, MuxOp::Ping);
        QCOMPARE(frames[3].channel, termChannel);
        QCOMPARE(frames[3].payload, QByteArrayLiteral("echo"));
        // The fs channel's frames in order, its small tail last.
        for (int i = 1; i < bulkFrames; ++i) {
            QCOMPARE(frames[3 + i].channel, fsChannel);
            QCOMPARE(frames[3 + i].payload.left(8), QByteArray::number(i).rightJustified(8, '0'));
        }
        QCOMPARE(frames.last().channel, fsChannel);
        QCOMPARE(frames.last().payload, QByteArrayLiteral("fs-tail"));
    }

    // A manifest's tarball names go into paths and URLs: only
    // cortlandd-<version>-linux-<arch>.tar.gz is taken.
    void remoteManifestRejectsUnexpectedFileNames() {
        QVERIFY(RemoteInstaller::isValidTarballName(QStringLiteral("cortlandd-0.1.0-linux-x86_64.tar.gz")));
        QVERIFY(RemoteInstaller::isValidTarballName(QStringLiteral("cortlandd-0.1.0+g1_rc-1-linux-aarch64.tar.gz")));
        for (const QString& bad : {QStringLiteral("../../cortlandd-0.1.0-linux-x86_64.tar.gz"),
                                   QStringLiteral("cortlandd-0.1.0-linux-x86_64.tar.gz/../x"),
                                   QStringLiteral("cortlandd-0.1.0-linux-x86_64.tar.gz;rm -rf ~"),
                                   QStringLiteral("cortlandd-0.1 0-linux-x86_64.tar.gz"),
                                   QStringLiteral("cortlandd-0.1.0-linux-X86.tar.gz"),
                                   QStringLiteral("/tmp/cortlandd-0.1.0-linux-x86_64.tar.gz"), QString()}) {
            QVERIFY2(!RemoteInstaller::isValidTarballName(bad), qPrintable(bad));
        }

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto manifestWith = [&](const QString& file) {
            QFile f(dir.filePath(QStringLiteral("manifest.json")));
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return RemoteInstaller::Manifest{};
            const QJsonObject entry{{QStringLiteral("file"), file}, {QStringLiteral("sha256"), QString(64, QLatin1Char('a'))}};
            f.write(QJsonDocument(QJsonObject{{QStringLiteral("version"), QStringLiteral("0.1.0")},
                                              {QStringLiteral("buildId"), QStringLiteral("0.1.0-test")},
                                              {QStringLiteral("arches"), QJsonObject{{QStringLiteral("x86_64"), entry}}}})
                        .toJson());
            f.close();
            RemoteInstaller installer;
            installer.setBundleDirOverride(dir.path());
            return installer.loadManifest();
        };
        const RemoteInstaller::Manifest good = manifestWith(QStringLiteral("cortlandd-0.1.0-linux-x86_64.tar.gz"));
        QVERIFY2(good.ok, qPrintable(good.error));
        QVERIFY(good.arches.contains(QStringLiteral("x86_64")));
        const RemoteInstaller::Manifest evil = manifestWith(QStringLiteral("../../../.ssh/authorized_keys"));
        QVERIFY(!evil.ok);
        QVERIFY(!evil.arches.contains(QStringLiteral("x86_64")));
    }

    void remoteMuxFramingAndHostValidation() {
        QByteArray wire = cortlandd::encodeMux(7, cortlandd::MuxOp::Data, QByteArrayLiteral("hello\x00world"));
        wire += cortlandd::encodeMuxOpenAck(7, true);
        wire += cortlandd::encodeMuxOpenAck(8, false, QStringLiteral("boom"));
        wire += cortlandd::encodeMux(0, cortlandd::MuxOp::Notice, QByteArrayLiteral("linger off"));

        QByteArray partial;
        QList<cortlandd::MuxPacket> packets;
        for (char c : wire) {
            partial.append(c);
            cortlandd::MuxPacket pkt;
            const auto r = cortlandd::decodeMux(partial, pkt);
            QVERIFY(r != cortlandd::MuxDecodeResult::Invalid);
            if (r == cortlandd::MuxDecodeResult::Ok) packets << pkt;
        }
        QCOMPARE(packets.size(), 4);
        QCOMPARE(packets[0].channel, uint32_t(7));
        QCOMPARE(packets[0].op, cortlandd::MuxOp::Data);
        QCOMPARE(packets[0].payload, QByteArrayLiteral("hello\x00world"));

        bool ok = false;
        QString err;
        QVERIFY(cortlandd::decodeMuxOpenAck(packets[1].payload, ok, err));
        QVERIFY(ok);
        QVERIFY(cortlandd::decodeMuxOpenAck(packets[2].payload, ok, err));
        QVERIFY(!ok);
        QCOMPARE(err, QStringLiteral("boom"));
        QCOMPARE(packets[3].op, cortlandd::MuxOp::Notice);
        QCOMPARE(packets[3].payload, QByteArrayLiteral("linger off"));

        // Host & remote_bin validation prevents SSH option / shell injection.
        QVERIFY(RemoteTransport::isValidRemoteHost(QStringLiteral("buildbox")));
        QVERIFY(RemoteTransport::isValidRemoteHost(QStringLiteral("alice@buildbox.local")));
        QVERIFY(!RemoteTransport::isValidRemoteHost(QStringLiteral("-oProxyCommand=id")));
        QVERIFY(!RemoteTransport::isValidRemoteHost(QStringLiteral("host;rm -rf /")));
        QVERIFY(!RemoteTransport::isValidRemoteHost(QStringLiteral("a@b@c")));
        QVERIFY(RemoteTransport::isValidRemoteBin(QStringLiteral("/usr/local/bin/cortlandd")));
        QVERIFY(!RemoteTransport::isValidRemoteBin(QStringLiteral("cortlandd; id")));

        QString cmdErr;
        RemoteHostSpec sshSpec;
        sshSpec.name = QStringLiteral("box");
        sshSpec.transport = QStringLiteral("ssh");
        sshSpec.host = QStringLiteral("alice@box");
        const QStringList cmd = RemoteTransport::buildTransportCommand(sshSpec, &cmdErr);
        QVERIFY2(!cmd.isEmpty(), qPrintable(cmdErr));
        QCOMPARE(cmd.first(), QStringLiteral("ssh"));
        QVERIFY(cmd.contains(QStringLiteral("BatchMode=yes")));
        QVERIFY(cmd.contains(QStringLiteral("--")));
        QCOMPARE(cmd.last(), QStringLiteral("cortlandd --bridge"));
    }

    void remoteAttachInputOutputRoundTrip() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-io-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY2(remoteDaemon.listen(), qPrintable(remoteDaemon.lastError()));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("test-remote");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        QString startErr;
        QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
        QVERIFY(transport.isConnected());
        DaemonPty::setRemoteTransport(&transport);

        // Control channel attaches through RemoteTransport and receives a windowToken.
        DaemonControlClient control;
        QVERIFY2(control.attach({}, {}, false, 3000), qPrintable(control.lastError()));
        QVERIFY(control.isAttached());
        QVERIFY(!control.windowToken().isEmpty());

        // Spawn a remote PTY session using serverPrepare and verify input/output round-trip.
        DaemonPty pty;
        QByteArray received;
        connect(&pty, &PtyBackend::output, this, [&](const QByteArray& chunk) { received.append(chunk); });
        QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("stty -echo; cat")},
                           dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(pty.lastError()));
        // Remote DaemonPty must never inspect local /proc/<pid>.
        QVERIFY(pty.foregroundWorkingDirectory().isEmpty());
        QVERIFY(pty.foregroundProcessName().isEmpty());
        QCOMPARE(pty.foregroundPgrp(), pid_t(-1));

        pty.write("hello-remote-step3\n");
        QTRY_VERIFY_WITH_TIMEOUT(received.contains("hello-remote-step3"), 5000);

        pty.closeSession();
        control.detach();
        DaemonPty::setRemoteTransport(nullptr);
        transport.stop();
    }

    // A fake bridge for RemoteTransport: answers Pings (all of them, or only
    // the first with "once"), acks Open, then streams `total` bytes on that
    // channel in `chunk`-byte Data packets every `gapMs`.
    static QString writeFakeBridge(const QTemporaryDir& dir) {
        const QString path = dir.filePath(QStringLiteral("fake_bridge.py"));
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly)) return {};
        f.write(R"PY(
import os, select, struct, sys, time
pongs, total, chunk, gap = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4]) / 1000.0
out = sys.stdout.buffer
def send(ch, op, payload=b""):
    out.write(struct.pack(">IIB", 5 + len(payload), ch, op) + payload)
    out.flush()
buf, answered, channel, sent, last = b"", 0, None, 0, 0.0
while True:
    wait = 0.05 if channel is None or sent >= total else max(0.0, last + gap - time.time())
    r, _, _ = select.select([0], [], [], wait)
    if r:
        data = os.read(0, 65536)
        if not data:
            break
        buf += data
    while len(buf) >= 9:
        n, ch, op = struct.unpack(">IIB", buf[:9])
        if len(buf) < 4 + n:
            break
        payload, buf = buf[9:4 + n], buf[4 + n:]
        if op == 5 and (pongs == "all" or answered == 0):
            answered += 1
            send(0, 6, payload)
        elif op == 1:
            send(ch, 2, b"\x01")
            channel, last = ch, time.time()
    if channel is not None and sent < total and time.time() >= last + gap:
        n = min(chunk, total - sent)
        send(channel, 3, bytes((sent + i) % 251 for i in range(n)) if n <= 4096 else (b"x" * n))
        sent += n
        last = time.time()
)PY");
        return path;
    }

    // A channel whose local reader falls behind pauses the link instead of
    // being closed once 16 MiB queue up: all of a 24 MiB stream arrives.
    void remoteTransportPausesBusyChannelInsteadOfClosing() {
        const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        QVERIFY2(!python.isEmpty(), "python3 not found on PATH");
        QTemporaryDir dir(QStringLiteral("/tmp/cd-flow-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString script = writeFakeBridge(dir);
        QVERIFY(!script.isEmpty());
        constexpr qint64 kTotal = 24 * 1024 * 1024;

        RemoteHostSpec spec;
        spec.name = QStringLiteral("flow");
        spec.transport = QStringLiteral("command");
        spec.command = {python, script, QStringLiteral("all"), QString::number(kTotal), QStringLiteral("32768"),
                        QStringLiteral("0")};
        RemoteTransport transport(spec);
        QString err;
        QVERIFY2(transport.start(5000, &err), qPrintable(err));
        const int fd = transport.openChannel(5000, &err);
        QVERIFY2(fd >= 0, qPrintable(err));
        const auto closeFd = qScopeGuard([&] {
            ::close(fd);
            transport.stop();
        });

        // Read nothing for a while: everything the fake sent piles up.
        QTest::qWait(1500);
        qint64 got = 0;
        QElapsedTimer t;
        t.start();
        while (got < kTotal && t.elapsed() < 15000) {
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 200) <= 0) continue;
            char buf[65536];
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n <= 0) break;
            got += n;
        }
        QCOMPARE(got, kTotal);
        QVERIFY(transport.isConnected());
    }

    // On a slow link the Pong waits behind bulk data; inbound bytes alone
    // keep the link alive. Once nothing at all arrives it still times out.
    void remoteTransportSlowBulkTransferKeepsLinkAlive() {
        const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        QVERIFY2(!python.isEmpty(), "python3 not found on PATH");
        QTemporaryDir dir(QStringLiteral("/tmp/cd-slowlink-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString script = writeFakeBridge(dir);
        QVERIFY(!script.isEmpty());
        constexpr qint64 kTotal = 30 * 1024;

        RemoteHostSpec spec;
        spec.name = QStringLiteral("slow");
        spec.transport = QStringLiteral("command");
        // Only the handshake Ping is answered; 1 KiB every 100 ms for 3 s.
        spec.command = {python, script, QStringLiteral("once"), QString::number(kTotal), QStringLiteral("1024"),
                        QStringLiteral("100")};
        RemoteTransport transport(spec);
        transport.setPingTimingForTest(200, 300);
        QString err;
        QVERIFY2(transport.start(5000, &err), qPrintable(err));
        const int fd = transport.openChannel(5000, &err);
        QVERIFY2(fd >= 0, qPrintable(err));
        const auto closeFd = qScopeGuard([&] {
            ::close(fd);
            transport.stop();
        });

        qint64 got = 0;
        QElapsedTimer t;
        t.start();
        while (got < kTotal && t.elapsed() < 8000) {
            QVERIFY2(transport.isConnected(), qPrintable(QStringLiteral("disconnected after %1 of %2 bytes, %3 ms")
                                                             .arg(got)
                                                             .arg(kTotal)
                                                             .arg(t.elapsed())));
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) continue;
            char buf[4096];
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n <= 0) break;
            got += n;
        }
        QCOMPARE(got, kTotal);
        QVERIFY(t.elapsed() > 2000);
        QTRY_VERIFY_WITH_TIMEOUT(!transport.isConnected(), 3000);
    }

    // The bridge side of the same flow control: when cortlandd reads a
    // channel slowly, the bridge stops reading stdin instead of closing the
    // channel at 16 MiB, and tells the window it is still there meanwhile.
    void bridgePausesStdinInsteadOfClosingChannel() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        QTemporaryDir dir(QStringLiteral("/tmp/cd-bridgeflow-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("fake.sock"));
        const int lfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        QVERIFY(lfd >= 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const QByteArray enc = QFile::encodeName(sock);
        std::memcpy(addr.sun_path, enc.constData(), size_t(enc.size()));
        QCOMPARE(::bind(lfd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
        QCOMPARE(::listen(lfd, 4), 0);
        int cfd = -1;
        const auto closeFds = qScopeGuard([&] {
            if (cfd >= 0) ::close(cfd);
            ::close(lfd);
        });

        QProcess bridge;
        bridge.start(daemonBin, {QStringLiteral("--bridge"), QStringLiteral("--socket"), sock,
                                 QStringLiteral("--no-control-socket"), QStringLiteral("--no-linger-check")});
        QVERIFY(bridge.waitForStarted(3000));
        const auto stopBridge = qScopeGuard([&] {
            bridge.closeWriteChannel();
            if (!bridge.waitForFinished(3000)) bridge.kill();
            bridge.waitForFinished(1000);
        });

        QByteArray fromBridge;
        QList<cortlandd::MuxPacket> packets;
        auto pump = [&] {
            fromBridge += bridge.readAllStandardOutput();
            cortlandd::MuxPacket pkt;
            while (cortlandd::decodeMux(fromBridge, pkt) == cortlandd::MuxDecodeResult::Ok) packets << pkt;
        };
        bridge.write(cortlandd::encodeMux(1, cortlandd::MuxOp::Open));
        QTRY_VERIFY_WITH_TIMEOUT((pump(), std::any_of(packets.cbegin(), packets.cend(), [](const auto& p) {
                                     return p.op == cortlandd::MuxOp::OpenAck && p.channel == 1;
                                 })),
                                 3000);
        pollfd lp{lfd, POLLIN, 0};
        QVERIFY(::poll(&lp, 1, 2000) == 1);
        cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        QVERIFY(cfd >= 0);

        constexpr qint64 kTotal = 24 * 1024 * 1024;
        const QByteArray chunk(32 * 1024, 'y');
        for (qint64 sent = 0; sent < kTotal; sent += chunk.size()) {
            bridge.write(cortlandd::encodeMux(1, cortlandd::MuxOp::Data, chunk));
        }
        // cortlandd reads nothing for a while.
        QTest::qWait(2500);
        pump();

        qint64 got = 0;
        QElapsedTimer t;
        t.start();
        while (got < kTotal && t.elapsed() < 20000) {
            char buf[65536];
            const ssize_t n = ::recv(cfd, buf, sizeof buf, 0);
            if (n > 0) {
                got += n;
                continue;
            }
            if (n == 0) break;
            QTest::qWait(5);
        }
        pump();
        QCOMPARE(got, kTotal);
        QVERIFY(std::none_of(packets.cbegin(), packets.cend(),
                             [](const auto& p) { return p.op == cortlandd::MuxOp::Close && p.channel == 1; }));
        // No Ping was sent, so a Pong is the paused bridge's keepalive.
        QVERIFY(std::any_of(packets.cbegin(), packets.cend(),
                            [](const auto& p) { return p.op == cortlandd::MuxOp::Pong && p.channel == 0; }));
    }

    void remoteDisconnectAndReconnect() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-reconn-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY2(remoteDaemon.listen(), qPrintable(remoteDaemon.lastError()));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("test-remote-reconn");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(50);
        QString startErr;
        QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
        DaemonPty::setRemoteTransport(&transport);

        DaemonControlClient control;
        QVERIFY2(control.attach({}, {}, false, 3000), qPrintable(control.lastError()));
        const QString savedToken = control.windowToken();
        QVERIFY(!savedToken.isEmpty());

        DaemonPty pty;
        QByteArray received;
        connect(&pty, &PtyBackend::output, this, [&](const QByteArray& chunk) { received.append(chunk); });
        QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("stty -echo; cat")},
                           dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(pty.lastError()));
        const QString sid = pty.sessionId();

        pty.write("before-drop\n");
        QTRY_VERIFY_WITH_TIMEOUT(received.contains("before-drop"), 5000);

        QSignalSpy disconnectedSpy(&transport, &RemoteTransport::disconnected);
        QSignalSpy connectedSpy(&transport, &RemoteTransport::connected);
        QSignalSpy controlReattachedSpy(&control, &DaemonControlClient::reattached);
        QSignalSpy ptyReconnectedSpy(&pty, &DaemonPty::reconnectedWithReplay);

        // Simulate network drop / laptop sleep by killing the bridge child.
        const pid_t bridgePid = transport.transportPidForTest();
        QVERIFY(bridgePid > 0);
        ::kill(bridgePid, SIGKILL);

        QTRY_VERIFY_WITH_TIMEOUT(disconnectedSpy.count() >= 1, 3000);
        // Keystrokes typed while disconnected must be dropped, never replayed later.
        pty.write("SHOULD_BE_DROPPED\n");

        // Transport auto-reconnects, control channel re-attaches, and PTY re-attaches.
        QTRY_VERIFY_WITH_TIMEOUT(connectedSpy.count() >= 1, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(controlReattachedSpy.count() >= 1, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(ptyReconnectedSpy.count() >= 1, 5000);
        QCOMPARE(control.windowToken(), savedToken);
        QCOMPARE(pty.sessionId(), sid);

        received.clear();
        pty.write("after-reconnect\n");
        QTRY_VERIFY_WITH_TIMEOUT(received.contains("after-reconnect"), 5000);
        QVERIFY(!received.contains("SHOULD_BE_DROPPED"));

        pty.closeSession();
        control.detach();
        DaemonPty::setRemoteTransport(nullptr);
        transport.stop();
    }

    void remoteStaleAttachTokenTakeover() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-token-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY(daemon.listen());

        DaemonControlClient win1;
        QVERIFY2(win1.attach(sock, ctrl, false, 2000), qPrintable(win1.lastError()));
        const QString token = win1.windowToken();
        QVERIFY(!token.isEmpty());

        // A different window (no token or wrong token) is refused with alreadyAttached.
        DaemonControlClient intruder;
        QVERIFY(!intruder.attach(sock, ctrl, false, 2000));
        QVERIFY(intruder.alreadyAttached());
        intruder.setWindowToken(QStringLiteral("wrong-token"));
        QVERIFY(!intruder.attach(sock, ctrl, false, 2000));
        QVERIFY(intruder.alreadyAttached());

        // The same window reconnecting after sleep while win1's stale socket is
        // still open presents the matching windowToken and replaces win1 cleanly.
        DaemonControlClient win1Reconnect;
        win1Reconnect.setWindowToken(token);
        QVERIFY2(win1Reconnect.attach(sock, ctrl, false, 2000), qPrintable(win1Reconnect.lastError()));
        QCOMPARE(win1Reconnect.windowToken(), token);

        win1.detach();
        win1Reconnect.detach();
    }

    void remoteVersionMismatchAndBuildSkew() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        // Part A: protocol v1 remote daemon is rejected cleanly without being killed.
        {
            QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-v1-XXXXXX"));
            QVERIFY(dir.isValid());
            const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));

            TestDaemon remoteV1(remoteSock);
            remoteV1.setProtocolVersionForTest(1);
            QVERIFY(remoteV1.listen());

            RemoteHostSpec spec;
            spec.name = QStringLiteral("remote-v1");
            spec.transport = QStringLiteral("command");
            spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                            QStringLiteral("--no-control-socket"), QStringLiteral("--no-linger-check")};

            RemoteTransport transport(spec);
            QVERIFY(transport.start(5000));
            DaemonPty::setRemoteTransport(&transport);

            SessionStore store(dir.filePath(QStringLiteral("session.json")));
            const QVariantMap check = store.checkDaemonOnStartup();
            QCOMPARE(check.value(QStringLiteral("legacyDaemon")).toBool(), true);
            QCOMPARE(check.value(QStringLiteral("versionMismatch")).toBool(), true);
            QVERIFY(check.value(QStringLiteral("notice")).toString().contains(QStringLiteral("Protocol mismatch")));

            QString takeErr;
            QVERIFY(!DaemonPty::takeoverDaemon({}, &takeErr));

            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        }

        // Part B: protocol v2 with different buildId is allowed without --takeover.
        {
            QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-skew-XXXXXX"));
            QVERIFY(dir.isValid());
            const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
            const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));

            TestDaemon remoteSkew(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                  cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
            remoteSkew.setBuildIdForTest(QStringLiteral("0.0.0-other-remote-build"));
            QVERIFY(remoteSkew.listen());

            RemoteHostSpec spec;
            spec.name = QStringLiteral("remote-skew");
            spec.transport = QStringLiteral("command");
            spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                            QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

            RemoteTransport transport(spec);
            QVERIFY(transport.start(5000));
            DaemonPty::setRemoteTransport(&transport);

            SessionStore store(dir.filePath(QStringLiteral("session.json")));
            const QVariantMap check = store.checkDaemonOnStartup();
            QCOMPARE(check.value(QStringLiteral("legacyDaemon")).toBool(), false);
            QCOMPARE(check.value(QStringLiteral("upgraded")).toBool(), false);
            QCOMPARE(check.value(QStringLiteral("buildMismatch")).toBool(), true);

            // Spawning a session still works cleanly across buildId skew.
            DaemonPty pty;
            QByteArray out;
            connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo skew-ok")},
                               dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("skew-ok"), 5000);
            pty.closeSession();

            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        }
    }

    void remoteSandboxCannotReachDaemon() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-sbx-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString workspace = dir.filePath(QStringLiteral("repo"));
        QVERIFY(QDir().mkpath(workspace));

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY(remoteDaemon.listen());

        RemoteHostSpec spec;
        spec.name = QStringLiteral("remote-sbx");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        QVERIFY(transport.start(5000));
        DaemonPty::setRemoteTransport(&transport);

        // 1. Local sandbox isolation: RemoteTransport uses anonymous socketpair()s
        //    (no local socket file created) and Sandbox::envToUnset strips daemon env vars.
        const int chFd = transport.openChannel(2000);
        QVERIFY(chFd >= 0);
        sockaddr_un peerAddr{};
        socklen_t peerLen = sizeof(peerAddr);
        QCOMPARE(::getpeername(chFd, reinterpret_cast<sockaddr*>(&peerAddr), &peerLen), 0);
        // Anonymous socketpair has no filesystem path (sun_path[0] == '\0').
        QCOMPARE(peerAddr.sun_path[0], '\0');
        ::close(chFd);

        const QStringList unset = Sandbox::envToUnset(
            {QStringLiteral("CORTLAND_DAEMON_SOCKET"), QStringLiteral("CORTLAND_DAEMON_BIN"), QStringLiteral("PATH")},
            {});
        QVERIFY(unset.contains(QStringLiteral("CORTLAND_DAEMON_SOCKET")));
        QVERIFY(unset.contains(QStringLiteral("CORTLAND_DAEMON_BIN")));

        // 2. Remote sandbox isolation: Sandbox::buildArgs masks remote cortlandd.sock
        //    with /dev/null even if its parent directory is exposed via extra_rw.
        Sandbox::Options opts;
        opts.workspaceRoot = workspace;
        opts.workingDirectory = workspace;
        opts.extraReadWrite = {dir.path()};
        opts.socketPath = remoteCtrl;
        opts.sandboxSocketPath = cortlandd::sandboxControlSocketPath(remoteCtrl);
        opts.daemonSocketPath = remoteSock;
        opts.unsetEnv = unset;
        const QStringList bwrapArgs = Sandbox::buildArgs(QStringLiteral("/bin/sh"), {}, opts);
        bool maskedDaemonSock = false;
        for (int i = 0; i + 2 < bwrapArgs.size(); ++i) {
            if (bwrapArgs[i] == QLatin1String("--ro-bind") && bwrapArgs[i + 1] == QLatin1String("/dev/null") &&
                bwrapArgs[i + 2] == remoteSock) {
                maskedDaemonSock = true;
                break;
            }
        }
        QVERIFY(maskedDaemonSock);

        // If bwrap works on this machine, also verify end-to-end that a remote
        // sandboxed pane spawned through RemoteTransport cannot see/connect to
        // remoteSock and has CORTLAND_DAEMON_SOCKET unset.
        const QString bwrap = Sandbox::bwrapPath();
        if (!bwrap.isEmpty()) {
            QProcess probe;
            probe.start(bwrap, {QStringLiteral("--ro-bind"), QStringLiteral("/"), QStringLiteral("/"),
                                QStringLiteral("--"), QStringLiteral("/bin/true")});
            if (probe.waitForFinished(2000) && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0) {
                DaemonPty sbxPty;
                sbxPty.setServerPrepare(true);
                sbxPty.setServerSpawnOptions({{QStringLiteral("sandbox"), true},
                                              {QStringLiteral("sandboxAllowNetwork"), false}});
                QByteArray out;
                connect(&sbxPty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
                const QString checkCmd = QStringLiteral(
                    "echo ENV=$CORTLAND_DAEMON_SOCKET; "
                    "if [ -S '%1' ]; then echo SOCK=VISIBLE; else echo SOCK=BLOCKED; fi")
                                             .arg(remoteSock);
                QVERIFY2(sbxPty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), checkCmd}, workspace, {}, 80,
                                      24, 0, 0),
                         qPrintable(sbxPty.lastError()));
                QTRY_VERIFY_WITH_TIMEOUT(out.contains("SOCK="), 5000);
                QVERIFY2(out.contains("ENV=\r\n") || out.contains("ENV=\n"), qPrintable(QString::fromUtf8(out)));
                QVERIFY2(out.contains("SOCK=BLOCKED"), qPrintable(QString::fromUtf8(out)));
                sbxPty.closeSession();
            }
        }

        DaemonPty::setRemoteTransport(nullptr);
        transport.stop();
    }

    static QString findBuiltCortlandGuiBin() {
        const QDir appDir(QCoreApplication::applicationDirPath());
        const QStringList candidates = {
            QDir::cleanPath(appDir.filePath(QStringLiteral("../cortland"))),
            QDir::cleanPath(appDir.filePath(QStringLiteral("../../build/cortland"))),
        };
        for (const QString& c : candidates) {
            if (!c.isEmpty() && QFileInfo(c).isExecutable()) return c;
        }
        return {};
    }

    void remoteServerPrepareEnvAndShellIntegration() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-env-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY2(remoteDaemon.listen(), qPrintable(remoteDaemon.lastError()));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("remote-env");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        QString startErr;
        QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
        DaemonPty::setRemoteTransport(&transport);

        // Attach remote control channel (remote: true leaves daemon m_windowEnv empty).
        DaemonControlClient control;
        QVERIFY2(control.attach({}, {}, false, 3000), qPrintable(control.lastError()));

        // 0. Verify systemd-run env forwarding keeps login/user vars and drops
        //    session-scoped vars that go stale when the SSH session ends.
        QVERIFY(cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("HOME")));
        QVERIFY(cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("PATH")));
        QVERIFY(cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("USER")));
        QVERIFY(cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("SHELL")));
        QVERIFY(cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("LANG")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("SSH_AUTH_SOCK")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("SSH_CONNECTION")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("SSH_CLIENT")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("SSH_TTY")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("SSH_ORIGINAL_COMMAND")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("XDG_SESSION_ID")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("XDG_SESSION_TYPE")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("MOTD_SHOWN")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("TERM")));
        QVERIFY(!cortlandd::shouldForwardSystemdEnvVar(QStringLiteral("CORTLAND_SOCKET_PATH")));

        // 1. Verify serverPrepare pane inherits HOME, PATH, USER, SHELL, LANG, TERM, CORTLAND_SOCKET_PATH.
        {
            DaemonPty pty;
            pty.setServerPrepare(true);
            QByteArray out;
            connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
            const QString cmd = QStringLiteral(
                "printf 'HOME=%s\\nPATH=%s\\nUSER=%s\\nSHELL=%s\\nLANG=%s\\nTERM=%s\\nSOCK=%s\\nDONE\\n' "
                "\"$HOME\" \"$PATH\" \"$USER\" \"$SHELL\" \"$LANG\" \"$TERM\" \"$CORTLAND_SOCKET_PATH\"");
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), cmd}, dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("DONE"), 5000);

            const QString text = QString::fromUtf8(out).replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
            const QProcessEnvironment daemonEnv = QProcessEnvironment::systemEnvironment();
            QVERIFY2(text.contains(QStringLiteral("HOME=") + daemonEnv.value(QStringLiteral("HOME")) + QLatin1Char('\n')),
                     qPrintable(text));
            QVERIFY2(text.contains(QStringLiteral("PATH=")) &&
                         !text.contains(QStringLiteral("PATH=\n")),
                     qPrintable(text));
            QVERIFY2(text.contains(QStringLiteral("USER=") + daemonEnv.value(QStringLiteral("USER")) + QLatin1Char('\n')),
                     qPrintable(text));
            if (!daemonEnv.value(QStringLiteral("SHELL")).isEmpty()) {
                QVERIFY2(text.contains(QStringLiteral("SHELL=") + daemonEnv.value(QStringLiteral("SHELL")) +
                                       QLatin1Char('\n')),
                         qPrintable(text));
            }
            if (!daemonEnv.value(QStringLiteral("LANG")).isEmpty()) {
                QVERIFY2(text.contains(QStringLiteral("LANG=") + daemonEnv.value(QStringLiteral("LANG")) +
                                       QLatin1Char('\n')),
                         qPrintable(text));
            }
            QVERIFY2(text.contains(QStringLiteral("TERM=xterm-256color\n")), qPrintable(text));
            QVERIFY2(text.contains(QStringLiteral("SOCK=") + remoteCtrl + QLatin1Char('\n')), qPrintable(text));
            pty.closeSession();
        }

        // 2. Verify a default shell started via serverPrepare (empty program/args)
        //    resolves its shell-integration rc file without "No such file or directory".
        {
            DaemonPty shellPty;
            shellPty.setServerPrepare(true);
            QByteArray out;
            connect(&shellPty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
            QVERIFY2(shellPty.start(QString(), {}, dir.path(), {}, 80, 24, 0, 0), qPrintable(shellPty.lastError()));
            shellPty.write("echo SHELL_INTEGRATION_OK\n");
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("SHELL_INTEGRATION_OK"), 5000);
            QVERIFY2(!out.contains("cortland.bash: No such file or directory") &&
                         !out.contains("/.config/cortland/shell-integration"),
                     qPrintable(QString::fromUtf8(out)));
            shellPty.closeSession();
        }

        control.detach();
        DaemonPty::setRemoteTransport(nullptr);
        transport.stop();
    }

    void remoteWindowQuitDetachesAndReopenReattaches() {
        const QString daemonBin = findBuiltCortlanddBin();
        const QString guiBin = findBuiltCortlandGuiBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        if (guiBin.isEmpty()) QSKIP("built cortland GUI binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-quit-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("d.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("c.sock"));
        const QString runDir = dir.filePath(QStringLiteral("run"));
        QVERIFY(QDir().mkpath(runDir));

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY2(remoteDaemon.listen(), qPrintable(remoteDaemon.lastError()));

        // Configure loopback remote host via transport = "command", and set
        // keep_running_on_quit = false to verify remote windows STILL detach
        // (never kill remote sessions) on quit.
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        {
            QFile cfg(cfgPath);
            QVERIFY(cfg.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QString content = QStringLiteral(
                "[behavior]\n"
                "confirm_close = false\n"
                "restore_session = false\n\n"
                "[sessions]\n"
                "keep_running_on_quit = false\n\n"
                "[[remote.hosts]]\n"
                "name = \"loopback\"\n"
                "transport = \"command\"\n"
                "command = [\"%1\", \"--bridge\", \"--socket\", \"%2\", \"--control-socket\", \"%3\", \"--no-linger-check\"]\n")
                                        .arg(daemonBin, remoteSock, remoteCtrl);
            cfg.write(content.toUtf8());
        }

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("QT_QPA_PLATFORMTHEME"), QString());
        env.insert(QStringLiteral("CORTLAND_CONFIG_FILE"), cfgPath);
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runDir);
        // Its own home: a starting window points the installed bar widget at itself.
        const QString home = dir.filePath(QStringLiteral("home"));
        QVERIFY(QDir().mkpath(home));
        env.insert(QStringLiteral("HOME"), home);
        for (const char* xdg : {"XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) env.remove(QString::fromLatin1(xdg));

        // 1. Launch remote window #1 with a shell running a marker + sleep.
        QProcess win1;
        win1.setProcessEnvironment(env);
        win1.setProcessChannelMode(QProcess::MergedChannels);
        win1.start(guiBin, {QStringLiteral("--remote"), QStringLiteral("loopback"), QStringLiteral("-e"),
                            QStringLiteral("sh -c 'echo REMOTE_QUIT_MARKER_99; exec sleep 60'")});
        QVERIFY2(win1.waitForStarted(5000), qPrintable(win1.errorString()));

        // Wait until the remote daemon has the session attached and has buffered the marker output.
        QString firstSessionId;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
                                     QJsonArray sessions;
                                     if (!DaemonPty::listSessions(sessions, remoteSock) || sessions.size() != 1)
                                         return false;
                                     const QJsonObject s = sessions.first().toObject();
                                     if (!s.value(QStringLiteral("attached")).toBool(false)) return false;
                                     if (s.value(QStringLiteral("replayBytes")).toInt(0) < 10) return false;
                                     firstSessionId = s.value(QStringLiteral("sessionId")).toString();
                                     return !firstSessionId.isEmpty();
                                 })(),
                                 10000);

        // 2. Quit window #1 via SIGTERM (triggers main.cpp signal handler -> app.quit() -> Main.qml onAboutToQuit()).
        ::kill(pid_t(win1.processId()), SIGTERM);
        QVERIFY2(win1.waitForFinished(5000), qPrintable(QString::fromUtf8(win1.readAll())));
        QCOMPARE(win1.exitCode(), 0);

        // 3. Verify the remote session survived quit: still 1 live, unattached session with the same sessionId.
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
                                     QJsonArray sessions;
                                     if (!DaemonPty::listSessions(sessions, remoteSock)) return false;
                                     if (sessions.size() != 1) return false;
                                     const QJsonObject s = sessions.first().toObject();
                                     return s.value(QStringLiteral("sessionId")).toString() == firstSessionId &&
                                            !s.value(QStringLiteral("exited")).toBool(true) &&
                                            !s.value(QStringLiteral("attached")).toBool(true);
                                 })(),
                                 5000);

        // 4. Reopen remote window #2 (no -e): must reattach to firstSessionId, NOT spawn a fresh shell.
        QProcess win2;
        win2.setProcessEnvironment(env);
        win2.setProcessChannelMode(QProcess::MergedChannels);
        win2.start(guiBin, {QStringLiteral("--remote"), QStringLiteral("loopback")});
        QVERIFY2(win2.waitForStarted(5000), qPrintable(win2.errorString()));

        QTRY_VERIFY_WITH_TIMEOUT(([&] {
                                     QJsonArray sessions;
                                     if (!DaemonPty::listSessions(sessions, remoteSock)) return false;
                                     if (sessions.size() != 1) return false;
                                     const QJsonObject s = sessions.first().toObject();
                                     return s.value(QStringLiteral("sessionId")).toString() == firstSessionId &&
                                            s.value(QStringLiteral("attached")).toBool(false);
                                 })(),
                                 10000);

        // Quit window #2 cleanly.
        ::kill(pid_t(win2.processId()), SIGTERM);
        QVERIFY2(win2.waitForFinished(5000), qPrintable(QString::fromUtf8(win2.readAll())));
        QCOMPARE(win2.exitCode(), 0);

        // Verify the earlier output is still in the session's replay buffer by attaching directly.
        DaemonPty verifyPty;
        QByteArray replayed;
        connect(&verifyPty, &PtyBackend::output, this, [&](const QByteArray& d) { replayed.append(d); });
        DaemonPty::setSocketPathOverride(remoteSock);
        QVERIFY2(verifyPty.attach(firstSessionId, 80, 24, 0, 0), qPrintable(verifyPty.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(replayed.contains("REMOTE_QUIT_MARKER_99"), 5000);
        verifyPty.closeSession();
    }

    // A remote window keeps its tab layouts in the remote cortlandd, and the
    // next remote window (which never restores the local session file)
    // reopens a 3-pane split tab as one tab with the same tree.
    void remoteWindowReopensSplitTabAsOneTab() {
        const QString daemonBin = findBuiltCortlanddBin();
        const QString guiBin = findBuiltCortlandGuiBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        if (guiBin.isEmpty()) QSKIP("built cortland GUI binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-remote-split-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("d.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("c.sock"));
        const QString runDir = dir.filePath(QStringLiteral("run"));
        const QString home = dir.filePath(QStringLiteral("home"));
        QVERIFY(QDir().mkpath(runDir));
        QVERIFY(QDir().mkpath(home));

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY2(remoteDaemon.listen(), qPrintable(remoteDaemon.lastError()));
        auto killRemote = qScopeGuard([&] { DaemonPty::killAllSessions(remoteSock); });

        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        {
            QFile cfg(cfgPath);
            QVERIFY(cfg.open(QIODevice::WriteOnly | QIODevice::Truncate));
            cfg.write(QStringLiteral("[behavior]\n"
                                     "confirm_close = false\n"
                                     "restore_session = false\n\n"
                                     "[[remote.hosts]]\n"
                                     "name = \"loopback\"\n"
                                     "transport = \"command\"\n"
                                     "command = [\"%1\", \"--bridge\", \"--socket\", \"%2\", \"--control-socket\", "
                                     "\"%3\", \"--no-linger-check\"]\n")
                          .arg(daemonBin, remoteSock, remoteCtrl)
                          .toUtf8());
        }
        // Window 1 splits its tab into three panes, each running something.
        const QString script1 = dir.filePath(QStringLiteral("split.txt"));
        {
            QFile f(script1);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("sleep 2500\n"
                    "run sleep 300\n"
                    "eval currentGrid.split(\"row\", newPaneId())\n"
                    "sleep 1500\n"
                    "run sleep 301\n"
                    "eval currentGrid.split(\"column\", newPaneId())\n"
                    "sleep 1500\n"
                    "run sleep 302\n"
                    "sleep 60000\n");
        }
        const QString script2 = dir.filePath(QStringLiteral("idle.txt"));
        {
            QFile f(script2);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("sleep 60000\n");
        }

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const QString& key : env.keys())
            if (key.startsWith(QLatin1String("CORTLAND_"))) env.remove(key);
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("QT_QPA_PLATFORMTHEME"), QString());
        env.insert(QStringLiteral("CORTLAND_CONFIG_FILE"), cfgPath);
        env.insert(QStringLiteral("HOME"), home);
        env.insert(QStringLiteral("XDG_STATE_HOME"), dir.filePath(QStringLiteral("state")));
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runDir);

        auto layoutsWithSessions = [&](int count) {
            QJsonArray sessions, layouts;
            QJsonArray out;
            if (!DaemonPty::listSessions(sessions, remoteSock, nullptr, &layouts)) return out;
            for (const QJsonValue& v : layouts)
                if (v.toObject().value(QStringLiteral("sessions")).toObject().size() == count) out.append(v);
            return out;
        };

        QProcess win1;
        win1.setProcessEnvironment(env);
        win1.setProcessChannelMode(QProcess::MergedChannels);
        win1.start(guiBin, {QStringLiteral("--remote"), QStringLiteral("loopback"), QStringLiteral("--script"), script1});
        QVERIFY2(win1.waitForStarted(5000), qPrintable(win1.errorString()));
        auto killWin1 = qScopeGuard([&] {
            if (win1.state() != QProcess::NotRunning) {
                win1.kill();
                win1.waitForFinished(3000);
            }
        });
        // The remote daemon holds one layout naming all three sessions.
        QTRY_COMPARE_WITH_TIMEOUT(layoutsWithSessions(3).size(), 1, 20000);
        const QJsonObject first = layoutsWithSessions(3).first().toObject();
        QCOMPARE(first.value(QStringLiteral("tree")).toObject().value(QStringLiteral("split")).toString(),
                 QStringLiteral("row"));
        QTRY_COMPARE_WITH_TIMEOUT(remoteDaemon.sessionCount(), 3, 5000);

        ::kill(pid_t(win1.processId()), SIGTERM);
        QVERIFY2(win1.waitForFinished(5000), qPrintable(QString::fromUtf8(win1.readAll())));
        QCOMPARE(win1.exitCode(), 0);
        QCOMPARE(remoteDaemon.sessionCount(), 3);

        // Window 2 reopens them in one tab: it sends that one tab's layout
        // (under its own tab id), with the same tree and sessions.
        QProcess win2;
        win2.setProcessEnvironment(env);
        win2.setProcessChannelMode(QProcess::MergedChannels);
        win2.start(guiBin, {QStringLiteral("--remote"), QStringLiteral("loopback"), QStringLiteral("--script"), script2});
        QVERIFY2(win2.waitForStarted(5000), qPrintable(win2.errorString()));
        auto killWin2 = qScopeGuard([&] {
            if (win2.state() != QProcess::NotRunning) {
                win2.kill();
                win2.waitForFinished(3000);
            }
        });
        const QString firstTab = first.value(QStringLiteral("tabId")).toString();
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
                                     const QJsonArray l = layoutsWithSessions(3);
                                     return l.size() == 1 &&
                                            l.first().toObject().value(QStringLiteral("tabId")).toString() != firstTab;
                                 })(),
                                 20000);
        const QJsonObject second = layoutsWithSessions(3).first().toObject();
        QCOMPARE(second.value(QStringLiteral("tree")).toObject(), first.value(QStringLiteral("tree")).toObject());
        QCOMPARE(second.value(QStringLiteral("sessions")).toObject(), first.value(QStringLiteral("sessions")).toObject());
        // No one-session tabs: every session is in the split tab.
        QCOMPARE(layoutsWithSessions(1).size(), 0);

        ::kill(pid_t(win2.processId()), SIGTERM);
        QVERIFY2(win2.waitForFinished(5000), qPrintable(QString::fromUtf8(win2.readAll())));
    }

    // ---- Step 3c: Remote install, update (with takeover), uninstall, checksum ----

    void remoteInstallOnConsentAndBoundary() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3c-install-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString bundleDir = dir.filePath(QStringLiteral("bundle"));
        const QString auditLog = dir.filePath(QStringLiteral("remote-install.log"));
        QVERIFY(QDir().mkpath(fakeHome + QStringLiteral("/.local/share/otherapp")));
        QVERIFY(QDir().mkpath(fakeRuntime));

        // Seed unrelated files to prove the strict ~/.local/share/cortland/ boundary.
        {
            QFile rc(fakeHome + QStringLiteral("/.bashrc"));
            QVERIFY(rc.open(QIODevice::WriteOnly));
            rc.write("# user bashrc\n");
            QFile other(fakeHome + QStringLiteral("/.local/share/otherapp/keep.txt"));
            QVERIFY(other.open(QIODevice::WriteOnly));
            other.write("untouched");
        }

        const QString arch = hostUnameArch();
        QString tarPath, sha;
        QVERIFY(createTestBundle(bundleDir, daemonBin, arch, QStringLiteral("0.1.0"),
                                 QStringLiteral("0.1.0-3c-test-v1"), &tarPath, &sha));

        RemoteInstaller installer;
        installer.setSshExec(makeFakeSsh(fakeHome, fakeRuntime));
        installer.setBundleDirOverride(bundleDir);
        installer.setAuditLogPathOverride(auditLog);
        installer.setLocalBuildIdOverride(QStringLiteral("0.1.0-3c-test-v1"));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("simhost");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("simhost");

        // 1. Read-only probe detects missing cortlandd without writing anything.
        const RemoteInstaller::ProbeResult pr =
            installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-3c-test-v1"));
        QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::NeedsInstall);
        QVERIFY(pr.tarball.ok);
        QCOMPARE(pr.tarball.pinnedSha256, sha);
        QVERIFY(!pr.tarball.official);  // bundleDirOverride -> dialog labels "unofficial build"
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote")));

        // 2. User consents -> install into ~/.local/share/cortland/remote/<ver>/ + atomic current symlink.
        QStringList stages;
        const RemoteInstaller::ActionResult inst = installer.installOrUpdate(
            spec, pr.tarball, /*isUpdate=*/false, {},
            [&](const QString& stage, const QString&) { stages << stage; });
        QVERIFY2(inst.ok, qPrintable(inst.error));
        QVERIFY(stages.contains(QStringLiteral("verifying_local")));
        QVERIFY(stages.contains(QStringLiteral("uploading")));
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/0.1.0/cortlandd")));
        QVERIFY(QFileInfo(fakeHome + QStringLiteral("/.local/share/cortland/remote/current")).isSymLink());

        // 3. Strict boundary check: no shell rc edits, no systemd units, sibling dirs intact.
        {
            QFile rc(fakeHome + QStringLiteral("/.bashrc"));
            QVERIFY(rc.open(QIODevice::ReadOnly));
            QCOMPARE(rc.readAll(), QByteArray("# user bashrc\n"));
            QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.zshrc")));
            QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.profile")));
            QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.config/systemd")));
            QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/otherapp/keep.txt")));
        }

        // 4. Connect via RemoteTransport command transport using the installed binary in fakeHome.
        const QString bashBin = QStandardPaths::findExecutable(QStringLiteral("bash"));
        QVERIFY2(!bashBin.isEmpty(), "bash not found on PATH");
        RemoteHostSpec bridgeSpec;
        bridgeSpec.name = QStringLiteral("simhost");
        bridgeSpec.transport = QStringLiteral("command");
        bridgeSpec.command = {QStringLiteral("/usr/bin/env"),
                              QStringLiteral("HOME=") + fakeHome,
                              QStringLiteral("SHELL=") + bashBin,
                              QStringLiteral("XDG_RUNTIME_DIR=") + fakeRuntime,
                              fakeHome + QStringLiteral("/.local/share/cortland/remote/current/cortlandd"),
                              QStringLiteral("--bridge"),
                              QStringLiteral("--remote-managed"),
                              QStringLiteral("--no-linger-check")};
        RemoteTransport transport(bridgeSpec);
        QString startErr;
        QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
        DaemonPty::setRemoteTransport(&transport);

        {
            DaemonPty pty;
            pty.setServerPrepare(true);
            QByteArray out;
            connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo INSTALLED_OK_77")},
                               fakeHome, {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("INSTALLED_OK_77"), 5000);
            pty.closeSession();
        }

        // Spawn a real interactive default shell and verify shell integration &
        // shims live strictly under ~/.local/share/cortland/remote/shell/ and
        // nothing is created under ~/.config/cortland/.
        {
            DaemonPty shellPty;
            shellPty.setServerPrepare(true);
            QByteArray shellOut;
            connect(&shellPty, &PtyBackend::output, this, [&](const QByteArray& d) { shellOut.append(d); });
            QVERIFY2(shellPty.start(QString(), {}, fakeHome, {}, 80, 24, 0, 0), qPrintable(shellPty.lastError()));
            shellPty.write("printf 'ACTIVE=%s SHIM=%s\\n' \"$CORTLAND_SHELL_INTEGRATION_ACTIVE\" \"$CORTLAND_SHIM_DIR\"\n");
            const QString expectedShim = fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/shims");
            QTRY_VERIFY2_WITH_TIMEOUT(
                shellOut.contains("ACTIVE=1") && shellOut.contains(expectedShim.toUtf8()),
                qPrintable(QString::fromUtf8(shellOut)), 5000);
            shellPty.closeSession();
        }

        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/shell-integration/cortland.bash")));
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/shims/claude")));
        QVERIFY2(!QFileInfo::exists(fakeHome + QStringLiteral("/.config/cortland")),
                 "managed remote install must not create anything under ~/.config/cortland");

        DaemonPty::setRemoteTransport(nullptr);
        transport.stop();

        // 5. Verify local audit log recorded install with host, version, sha256.
        QFile lf(auditLog);
        QVERIFY(lf.open(QIODevice::ReadOnly));
        const QJsonObject logEntry = QJsonDocument::fromJson(lf.readAll().trimmed()).object();
        QCOMPARE(logEntry.value(QStringLiteral("action")).toString(), QStringLiteral("install"));
        QCOMPARE(logEntry.value(QStringLiteral("host")).toString(), QStringLiteral("simhost"));
        QCOMPARE(logEntry.value(QStringLiteral("version")).toString(), QStringLiteral("0.1.0"));
        QCOMPARE(logEntry.value(QStringLiteral("sha256")).toString(), sha);
        QVERIFY(logEntry.value(QStringLiteral("ok")).toBool());

        // 6. Uninstall removes ~/.local/share/cortland/remote/ (including shell/)
        //    and leaves no Cortland files outside ~/.local/share/cortland/.
        const auto uninst = installer.uninstall(spec, /*forceStopSessions=*/true);
        QVERIFY2(uninst.ok, qPrintable(uninst.error));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.config/cortland")));
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/otherapp/keep.txt")));
    }

    void remoteInstallCancelAndConnectWithoutIt() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3c-cancel-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString bundleDir = dir.filePath(QStringLiteral("bundle"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeRuntime));

        const QString arch = hostUnameArch();
        QString sha;
        QVERIFY(createTestBundle(bundleDir, daemonBin, arch, QStringLiteral("0.1.0"),
                                 QStringLiteral("0.1.0-3c-cancel"), nullptr, &sha));

        RemoteInstaller installer;
        installer.setSshExec(makeFakeSsh(fakeHome, fakeRuntime));
        installer.setBundleDirOverride(bundleDir);

        RemoteHostSpec spec;
        spec.name = QStringLiteral("simhost");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("simhost");

        const RemoteInstaller::ProbeResult pr =
            installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-3c-cancel"));
        QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::NeedsInstall);

        // Cancel: produces manual install steps and leaves host completely untouched.
        const QString manual = RemoteInstaller::manualInstallInstructions(spec.host, pr.tarball);
        QVERIFY(manual.contains(sha));
        QVERIFY(manual.contains(QStringLiteral("~/.local/share/cortland/remote/")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote")));

        // Connect without it: produces plain ssh command (rejects option injection) and leaves host untouched.
        QString sshErr;
        const QStringList cmd = RemoteInstaller::plainSshCommand(spec.host, &sshErr);
        QCOMPARE(cmd, (QStringList{QStringLiteral("ssh"), QStringLiteral("--"), QStringLiteral("simhost")}));
        QVERIFY(RemoteInstaller::plainSshCommand(QStringLiteral("-oProxyCommand=id"), &sshErr).isEmpty());
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote")));
    }

    void remoteUpdateWithTakeoverKeepsSessionAlive() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3c-update-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString bundleV1 = dir.filePath(QStringLiteral("bundle-v1"));
        const QString bundleV2 = dir.filePath(QStringLiteral("bundle-v2"));
        const QString auditLog = dir.filePath(QStringLiteral("remote-install.log"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeRuntime));

        const QString arch = hostUnameArch();
        QString shaV1, shaV2;
        QVERIFY(createTestBundle(bundleV1, daemonBin, arch, QStringLiteral("0.1.0"),
                                 QStringLiteral("0.1.0-3c-takeover-v1"), nullptr, &shaV1));
        QVERIFY(createTestBundle(bundleV2, daemonBin, arch, QStringLiteral("0.1.1"),
                                 QStringLiteral("0.1.1-3c-takeover-v2"), nullptr, &shaV2));

        // 1. Install v1.
        RemoteInstaller instV1;
        instV1.setSshExec(makeFakeSsh(fakeHome, fakeRuntime));
        instV1.setBundleDirOverride(bundleV1);
        instV1.setAuditLogPathOverride(auditLog);
        instV1.setLocalBuildIdOverride(QStringLiteral("0.1.0-3c-takeover-v1"));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("simhost");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("simhost");

        const auto pr1 = instV1.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-3c-takeover-v1"));
        QCOMPARE(pr1.status, RemoteInstaller::ProbeStatus::NeedsInstall);
        QVERIFY2(instV1.installOrUpdate(spec, pr1.tarball, false).ok, "v1 install failed");

        // 2. Start v1 daemon via bridge and spawn an interactive session that stays alive.
        RemoteHostSpec bridgeSpec;
        bridgeSpec.name = QStringLiteral("simhost");
        bridgeSpec.transport = QStringLiteral("command");
        bridgeSpec.command = {QStringLiteral("/usr/bin/env"),
                              QStringLiteral("HOME=") + fakeHome,
                              QStringLiteral("XDG_RUNTIME_DIR=") + fakeRuntime,
                              fakeHome + QStringLiteral("/.local/share/cortland/remote/current/cortlandd"),
                              QStringLiteral("--bridge"),
                              QStringLiteral("--no-linger-check")};
        QString liveSessionId;
        {
            RemoteTransport transport(bridgeSpec);
            QString err;
            QVERIFY2(transport.start(5000, &err), qPrintable(err));
            DaemonPty::setRemoteTransport(&transport);

            {
                DaemonPty pty;
                pty.setServerPrepare(true);
                QByteArray out;
                connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
                QVERIFY2(pty.start(QStringLiteral("/bin/sh"),
                                   {QStringLiteral("-c"), QStringLiteral("echo BEFORE_TAKEOVER_42; exec cat")}, fakeHome,
                                   {}, 80, 24, 0, 0),
                         qPrintable(pty.lastError()));
                QTRY_VERIFY_WITH_TIMEOUT(out.contains("BEFORE_TAKEOVER_42"), 5000);
                liveSessionId = pty.sessionId();
                QVERIFY(!liveSessionId.isEmpty());
                // Leaving scope destroys DaemonPty (detaches without killing the session).
            }
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        }

        // 3. Probe with v2 client -> NeedsUpdate, activeSessions == 1.
        RemoteInstaller instV2;
        instV2.setSshExec(makeFakeSsh(fakeHome, fakeRuntime));
        instV2.setBundleDirOverride(bundleV2);
        instV2.setAuditLogPathOverride(auditLog);
        instV2.setLocalBuildIdOverride(QStringLiteral("0.1.1-3c-takeover-v2"));

        const auto pr2 = instV2.probe(spec, QStringLiteral("0.1.1"), QStringLiteral("0.1.1-3c-takeover-v2"));
        QCOMPARE(pr2.status, RemoteInstaller::ProbeStatus::NeedsUpdate);
        QCOMPARE(pr2.activeSessions, 1);

        // The update's cleanup removes old versions only: shell integration
        // under remote/shell/ (the panes' --rcfile) must survive it.
        const QString shellMarker =
            fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/shell-integration/keep-me");
        QVERIFY(QDir().mkpath(QFileInfo(shellMarker).path()));
        {
            QFile marker(shellMarker);
            QVERIFY(marker.open(QIODevice::WriteOnly));
        }

        // 4. Consent to update -> remote-side --takeover-detached hands off the live session to v2.
        const auto upd = instV2.installOrUpdate(spec, pr2.tarball, /*isUpdate=*/true, pr2.remoteVersion);
        QVERIFY2(upd.ok, qPrintable(upd.error));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/0.1.0")));
        QVERIFY2(QFileInfo::exists(shellMarker), "update cleanup deleted remote/shell/");
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/0.1.1/cortlandd")));

        // 5. Verify the running daemon is now v2 AND the session survived takeover and is interactive!
        const QString remoteSock = fakeRuntime + QStringLiteral("/cortland/cortlandd.sock");
        const DaemonProbeResult probe = DaemonPty::probeDaemon(remoteSock);
        QVERIFY(probe.running);
        QCOMPARE(probe.buildId, QStringLiteral("0.1.1-3c-takeover-v2"));

        DaemonPty::setSocketPathOverride(remoteSock);
        {
            DaemonPty reattach;
            QByteArray out;
            connect(&reattach, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
            QVERIFY2(reattach.attach(liveSessionId, 80, 24, 0, 0), qPrintable(reattach.lastError()));
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("BEFORE_TAKEOVER_42"), 5000);
            reattach.write("AFTER_TAKEOVER_99\n");
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("AFTER_TAKEOVER_99"), 5000);
            reattach.closeSession();
        }
        DaemonPty::setSocketPathOverride({});

        // 6. Verify per-host always_update config persistence (off by default).
        Config cfg(cfgPath);
        QVERIFY(!cfg.remoteHostAlwaysUpdate(QStringLiteral("simhost")));
        QVERIFY(cfg.setRemoteHostAlwaysUpdate(QStringLiteral("simhost"), true));
        QVERIFY(cfg.remoteHostAlwaysUpdate(QStringLiteral("simhost")));
        QVERIFY(cfg.setRemoteHostAlwaysUpdate(QStringLiteral("simhost"), false));
        QVERIFY(!cfg.remoteHostAlwaysUpdate(QStringLiteral("simhost")));

        // Clean up temp daemon.
        instV2.uninstall(spec, /*forceStopSessions=*/true);
    }

    void remotePathInstalledDaemonUntouched() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3c-path-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString fakePathBinDir = dir.filePath(QStringLiteral("distro-bin"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeRuntime));
        QVERIFY(QDir().mkpath(fakePathBinDir));

        // Put a distro-installed cortlandd on fake remote PATH with an older buildId.
        const QString distroBin = fakePathBinDir + QStringLiteral("/cortlandd");
        {
            QFile f(distroBin);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QStringLiteral("#!/bin/sh\nexport CORTLAND_DAEMON_BUILD_ID='0.0.9-distro'\nexec '%1' \"$@\"\n")
                        .arg(daemonBin)
                        .toUtf8());
            f.close();
            QFile::setPermissions(distroBin, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }

        RemoteInstaller installer;
        installer.setSshExec(makeFakeSsh(fakeHome, fakeRuntime, fakePathBinDir));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("pkgbox");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("pkgbox");

        // Probe must pick PATH daemon, never offer install/update, and surface the package-manager notice.
        const auto pr = installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-local-newer"));
        QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::UsePath);
        QVERIFY(!pr.isManaged);
        QVERIFY2(pr.pathNotice.contains(QStringLiteral("comes from a package; update it with your package manager")),
                 qPrintable(pr.pathNotice));

        // Uninstall must refuse to touch the PATH daemon.
        const auto un = installer.uninstall(spec, /*forceStopSessions=*/true);
        QVERIFY(!un.ok);
        QVERIFY2(un.error.contains(QStringLiteral("package")), qPrintable(un.error));
        QVERIFY(QFileInfo::exists(distroBin));
    }

    void remoteUninstallWarnsIfSessionsRunAndRemovesOnlyCortlandDir() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3c-uninstall-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString bundleDir = dir.filePath(QStringLiteral("bundle"));
        const QString auditLog = dir.filePath(QStringLiteral("remote-install.log"));
        QVERIFY(QDir().mkpath(fakeHome + QStringLiteral("/.local/share/cortland")));
        QVERIFY(QDir().mkpath(fakeRuntime));

        {
            QFile rc(fakeHome + QStringLiteral("/.bashrc"));
            QVERIFY(rc.open(QIODevice::WriteOnly));
            rc.write("export FOO=1\n");
            QFile sib(fakeHome + QStringLiteral("/.local/share/keepme.txt"));
            QVERIFY(sib.open(QIODevice::WriteOnly));
            sib.write("keep");
            // A sibling file inside ~/.local/share/cortland/ (e.g. desktop Cortland data)
            // MUST survive remote uninstall.
            QFile desktopData(fakeHome + QStringLiteral("/.local/share/cortland/desktop-data.txt"));
            QVERIFY(desktopData.open(QIODevice::WriteOnly));
            desktopData.write("desktop-keep");
        }

        const QString arch = hostUnameArch();
        QVERIFY(createTestBundle(bundleDir, daemonBin, arch, QStringLiteral("0.1.0"),
                                 QStringLiteral("0.1.0-3c-uninst")));

        RemoteInstaller installer;
        installer.setSshExec(makeFakeSsh(fakeHome, fakeRuntime));
        installer.setBundleDirOverride(bundleDir);
        installer.setAuditLogPathOverride(auditLog);
        installer.setLocalBuildIdOverride(QStringLiteral("0.1.0-3c-uninst"));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("simhost");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("simhost");

        const auto pr = installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-3c-uninst"));
        QVERIFY(installer.installOrUpdate(spec, pr.tarball, false).ok);

        // Start a running session on the simulated remote daemon.
        RemoteHostSpec bridgeSpec;
        bridgeSpec.name = QStringLiteral("simhost");
        bridgeSpec.transport = QStringLiteral("command");
        bridgeSpec.command = {QStringLiteral("/usr/bin/env"),
                              QStringLiteral("HOME=") + fakeHome,
                              QStringLiteral("XDG_RUNTIME_DIR=") + fakeRuntime,
                              fakeHome + QStringLiteral("/.local/share/cortland/remote/current/cortlandd"),
                              QStringLiteral("--bridge"),
                              QStringLiteral("--no-linger-check")};
        {
            RemoteTransport transport(bridgeSpec);
            QVERIFY(transport.start(5000));
            DaemonPty::setRemoteTransport(&transport);
            {
                DaemonPty pty;
                pty.setServerPrepare(true);
                QVERIFY(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 60")},
                                  fakeHome, {}, 80, 24, 0, 0));
            }
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        }

        // 1. Uninstall without forceStopSessions must warn and refuse until confirmed.
        const auto warn = installer.uninstall(spec, /*forceStopSessions=*/false);
        QVERIFY(!warn.ok);
        QVERIFY(warn.needsConfirmation);
        QCOMPARE(warn.activeSessions, 1);
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/current/cortlandd")));

        // 2. Confirmed uninstall stops daemon and removes ONLY ~/.local/share/cortland/remote/.
        const auto done = installer.uninstall(spec, /*forceStopSessions=*/true);
        QVERIFY2(done.ok, qPrintable(done.error));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote")));
        // Sibling file in ~/.local/share/cortland/ MUST survive uninstall (parent not removed when non-empty).
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/desktop-data.txt")));
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/keepme.txt")));
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.bashrc")));

        // 3. Verify empty/root HOME guard refuses to run.
        RemoteInstaller badHomeInstaller;
        badHomeInstaller.setSshExec([&](const QString&, const QString& cmd, const QByteArray&, int t) {
            QProcess proc;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("HOME"), QStringLiteral("/"));
            proc.setProcessEnvironment(env);
            proc.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), cmd});
            RemoteInstaller::SshExecResult r;
            r.started = proc.waitForStarted(3000);
            proc.closeWriteChannel();
            proc.waitForFinished(t);
            r.exitCode = proc.exitCode();
            r.stderrData = proc.readAllStandardError();
            r.error = QString::fromUtf8(r.stderrData).trimmed();
            return r;
        });
        const auto badProbe = badHomeInstaller.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0"));
        QCOMPARE(badProbe.status, RemoteInstaller::ProbeStatus::Error);
        QVERIFY2(badProbe.error.contains(QStringLiteral("HOME")), qPrintable(badProbe.error));

        // Daemon socket must no longer be answering.
        QVERIFY(!DaemonPty::probeDaemon(fakeRuntime + QStringLiteral("/cortland/cortlandd.sock")).running);

        // Audit log must contain an uninstall record.
        QFile lf(auditLog);
        QVERIFY(lf.open(QIODevice::ReadOnly));
        const QList<QByteArray> lines = lf.readAll().trimmed().split('\n');
        QVERIFY(lines.size() >= 2);
        const QJsonObject last = QJsonDocument::fromJson(lines.last()).object();
        QCOMPARE(last.value(QStringLiteral("action")).toString(), QStringLiteral("uninstall"));
        QVERIFY(last.value(QStringLiteral("ok")).toBool());
    }

    void remoteInstallChecksumMismatchRefusesToRun() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3c-sha-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString bundleDir = dir.filePath(QStringLiteral("bundle"));
        const QString auditLog = dir.filePath(QStringLiteral("remote-install.log"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeRuntime));

        const QString arch = hostUnameArch();
        QString tarPath;
        QVERIFY(createTestBundle(bundleDir, daemonBin, arch, QStringLiteral("0.1.0"),
                                 QStringLiteral("0.1.0-3c-sha"), &tarPath));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("simhost");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("simhost");

        // Case A: Remote-side corruption in transit -> remote sha256sum rejects before unpacking.
        {
            RemoteInstaller installer;
            installer.setSshExec(makeFakeSsh(fakeHome, fakeRuntime, {}, [](const QByteArray& in) {
                QByteArray corrupted = in;
                if (!corrupted.isEmpty()) corrupted[corrupted.size() - 1] ^= 0xFF;
                return corrupted;
            }));
            installer.setBundleDirOverride(bundleDir);
            installer.setAuditLogPathOverride(auditLog);
            installer.setLocalBuildIdOverride(QStringLiteral("0.1.0-3c-sha"));

            const auto pr = installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-3c-sha"));
            QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::NeedsInstall);
            const auto res = installer.installOrUpdate(spec, pr.tarball, false);
            QVERIFY(!res.ok);
            QVERIFY2(res.error.contains(QStringLiteral("SHA-256")), qPrintable(res.error));
            QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/current")));
            QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/0.1.0")));
        }

        // Case B: Local tarball tampered against pinned manifest -> refused before upload even starts.
        {
            QFile tf(tarPath);
            QVERIFY(tf.open(QIODevice::Append));
            tf.write("TAMPERED");
            tf.close();

            bool sshCalledForUpload = false;
            RemoteInstaller installer;
            auto baseSsh = makeFakeSsh(fakeHome, fakeRuntime);
            installer.setSshExec([&](const QString& h, const QString& cmd, const QByteArray& in, int t) {
                if (!in.isEmpty()) sshCalledForUpload = true;
                return baseSsh(h, cmd, in, t);
            });
            installer.setBundleDirOverride(bundleDir);
            installer.setAuditLogPathOverride(auditLog);
            installer.setLocalBuildIdOverride(QStringLiteral("0.1.0-3c-sha"));

            const auto pr = installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-3c-sha"));
            QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::NeedsInstall);
            const auto res = installer.installOrUpdate(spec, pr.tarball, false);
            QVERIFY(!res.ok);
            QVERIFY(!sshCalledForUpload);
            QVERIFY2(res.error.contains(QStringLiteral("SHA-256")), qPrintable(res.error));
            QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/current")));
        }
    }

    void bridgeStartStrategyAllFourCombos() {
        using cortlandd::BridgeStartMethod;
        using cortlandd::chooseBridgeStartStrategy;

        // 1. Linger=yes, KillUserProcesses=false -> systemd-run, no warning.
        {
            const auto d = chooseBridgeStartStrategy(true, false, QStringLiteral("beeworker"));
            QCOMPARE(d.method, BridgeStartMethod::SystemdRun);
            QVERIFY(d.warning.isEmpty());
        }
        // 2. Linger=yes, KillUserProcesses=true -> systemd-run, no warning.
        {
            const auto d = chooseBridgeStartStrategy(true, true, QStringLiteral("beeworker"));
            QCOMPARE(d.method, BridgeStartMethod::SystemdRun);
            QVERIFY(d.warning.isEmpty());
        }
        // 3. Linger=no, KillUserProcesses=false -> tmux-style setsid, no warning.
        {
            const auto d = chooseBridgeStartStrategy(false, false, QStringLiteral("beeworker"));
            QCOMPARE(d.method, BridgeStartMethod::Setsid);
            QVERIFY(d.warning.isEmpty());
        }
        // 4. Linger=no, KillUserProcesses=true -> setsid + warning naming host and loginctl enable-linger.
        {
            const auto d = chooseBridgeStartStrategy(false, true, QStringLiteral("beeworker"));
            QCOMPARE(d.method, BridgeStartMethod::Setsid);
            QCOMPARE(d.warning,
                     QStringLiteral("This host stops your processes when you log out, so sessions here end when you "
                                    "disconnect. To keep them running, run this on beeworker: loginctl enable-linger"));
        }
    }

    void bridgeSetsidChildSurvivesBridgeExit() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-setsid-survive-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sockPath = dir.filePath(QStringLiteral("d.sock"));

        // Start a bridge pointing at a non-existent temp socket so the bridge
        // auto-starts cortlandd via the setsid double-fork path.
        RemoteHostSpec bridgeSpec;
        bridgeSpec.name = QStringLiteral("setsid-test");
        bridgeSpec.transport = QStringLiteral("command");
        bridgeSpec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), sockPath,
                              QStringLiteral("--no-control-socket"), QStringLiteral("--no-linger-check")};

        QString sessionId;
        {
            RemoteTransport transport(bridgeSpec);
            QString err;
            QVERIFY2(transport.start(5000, &err), qPrintable(err));
            DaemonPty::setRemoteTransport(&transport);

            {
                DaemonPty pty;
                QByteArray out;
                connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
                QVERIFY2(pty.start(QStringLiteral("/bin/sh"),
                                   {QStringLiteral("-c"), QStringLiteral("echo SETSID_SURVIVE_88; exec sleep 60")},
                                   dir.path(), {}, 80, 24, 0, 0),
                         qPrintable(pty.lastError()));
                QTRY_VERIFY_WITH_TIMEOUT(out.contains("SETSID_SURVIVE_88"), 5000);
                sessionId = pty.sessionId();
                QVERIFY(!sessionId.isEmpty());
            }

            // Explicitly kill/stop the bridge process (simulating SSH disconnect).
            const pid_t bridgePid = transport.transportPidForTest();
            QVERIFY(bridgePid > 0);
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        }

        // The setsid-detached cortlandd must still be alive and serving our session.
        QTest::qWait(200);
        const DaemonProbeResult probe = DaemonPty::probeDaemon(sockPath);
        QVERIFY2(probe.running, "setsid-started cortlandd died when bridge exited");

        DaemonPty::setSocketPathOverride(sockPath);
        {
            DaemonPty reattach;
            QByteArray out;
            connect(&reattach, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
            QVERIFY2(reattach.attach(sessionId, 80, 24, 0, 0), qPrintable(reattach.lastError()));
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("SETSID_SURVIVE_88"), 5000);
            reattach.closeSession();
        }
        DaemonPty::setSocketPathOverride({});

        // Clean up the temp daemon cleanly via --stop.
        QProcess stopProc;
        stopProc.start(daemonBin, {QStringLiteral("--socket"), sockPath, QStringLiteral("--stop")});
        QVERIFY(stopProc.waitForFinished(5000));
        QCOMPARE(stopProc.exitCode(), 0);
        QVERIFY(!DaemonPty::probeDaemon(sockPath).running);
    }

private:
    static RemoteInstaller::SshExecFn makeFakeSsh(const QString& fakeHome, const QString& fakeRuntime,
                                                  const QString& extraPath = {},
                                                  std::function<QByteArray(const QByteArray&)> stdinTransform = {}) {
        // Build a clean PATH dir with standard POSIX tools but WITHOUT any
        // host-installed /usr/bin/cortlandd so we accurately simulate a remote
        // host that doesn't have cortlandd on PATH.
        const QString cleanBin = fakeHome + QStringLiteral("/.fake-usr-bin");
        QDir().mkpath(cleanBin);
        for (const char* tool : {"sh", "uname", "mkdir", "rm", "rmdir", "mv", "ln", "cat", "tar", "gzip", "sha256sum",
                                 "awk", "chmod", "head", "basename", "printf", "sleep", "env", "base64"}) {
            const QString dst = cleanBin + QLatin1Char('/') + QString::fromLatin1(tool);
            if (!QFileInfo::exists(dst)) {
                const QString src = QStandardPaths::findExecutable(QString::fromLatin1(tool));
                if (!src.isEmpty()) QFile::link(src, dst);
            }
        }
        return [=](const QString& /*host*/, const QString& remoteCmd, const QByteArray& stdinData,
                   int timeoutMs) -> RemoteInstaller::SshExecResult {
            QProcess proc;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("HOME"), fakeHome);
            env.insert(QStringLiteral("XDG_RUNTIME_DIR"), fakeRuntime);
            env.insert(QStringLiteral("XDG_CONFIG_HOME"), fakeHome + QStringLiteral("/.config"));
            env.insert(QStringLiteral("XDG_STATE_HOME"), fakeHome + QStringLiteral("/.local/state"));
            env.insert(QStringLiteral("PATH"),
                       extraPath.isEmpty() ? cleanBin : (extraPath + QLatin1Char(':') + cleanBin));
            env.remove(QStringLiteral("CORTLAND_SOCKET_PATH"));
            env.remove(QStringLiteral("CORTLAND_DAEMON_SOCKET"));
            env.remove(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"));
            proc.setProcessEnvironment(env);
            proc.setWorkingDirectory(fakeHome);
            proc.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), remoteCmd});
            RemoteInstaller::SshExecResult res;
            if (!proc.waitForStarted(5000)) {
                res.error = proc.errorString();
                return res;
            }
            res.started = true;
            const QByteArray payload = stdinTransform ? stdinTransform(stdinData) : stdinData;
            if (!payload.isEmpty()) proc.write(payload);
            proc.closeWriteChannel();
            if (!proc.waitForFinished(timeoutMs)) {
                proc.kill();
                proc.waitForFinished(1000);
                res.error = QStringLiteral("fake-ssh timed out");
                return res;
            }
            res.exitCode = proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
            res.stdoutData = proc.readAllStandardOutput();
            res.stderrData = proc.readAllStandardError();
            if (res.exitCode != 0) res.error = QString::fromUtf8(res.stderrData).trimmed();
            return res;
        };
    }

    static bool createTestBundle(const QString& bundleDir, const QString& realDaemonBin, const QString& arch,
                                 const QString& version, const QString& buildId, QString* outTarPath = nullptr,
                                 QString* outSha256 = nullptr) {
        QDir().mkpath(bundleDir);
        QTemporaryDir stage(QStringLiteral("/tmp/cd-bundle-stage-XXXXXX"));
        if (!stage.isValid()) return false;

        const QString wrapperPath = stage.filePath(QStringLiteral("cortlandd"));
        QFile w(wrapperPath);
        if (!w.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        const QString script = QStringLiteral(
                                   "#!/bin/sh\n"
                                   "export CORTLAND_DAEMON_BUILD_ID='%1'\n"
                                   "exec '%2' \"$@\"\n")
                                   .arg(buildId, realDaemonBin);
        w.write(script.toUtf8());
        w.close();
        QFile::setPermissions(wrapperPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                                               QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                                               QFileDevice::ReadOther | QFileDevice::ExeOther);

        const QString tarName = QStringLiteral("cortlandd-%1-linux-%2.tar.gz").arg(version, arch);
        const QString tarPath = QDir::cleanPath(bundleDir + QLatin1Char('/') + tarName);
        QProcess tar;
        tar.start(QStringLiteral("tar"), {QStringLiteral("-czf"), tarPath, QStringLiteral("-C"), stage.path(),
                                          QStringLiteral("cortlandd")});
        if (!tar.waitForFinished(10000) || tar.exitCode() != 0) return false;

        const QString sha = RemoteInstaller::fileSha256Hex(tarPath);
        if (sha.isEmpty()) return false;

        const QJsonObject manifest{
            {QStringLiteral("version"), version},
            {QStringLiteral("buildId"), buildId},
            {QStringLiteral("arches"),
             QJsonObject{{arch, QJsonObject{
                                    {QStringLiteral("file"), tarName},
                                    {QStringLiteral("sha256"), sha},
                                    {QStringLiteral("downloadBytes"), QFileInfo(tarPath).size()},
                                    {QStringLiteral("unpackedBytes"), QFileInfo(wrapperPath).size()},
                                    {QStringLiteral("glibcBaseline"), QStringLiteral("2.35")},
                                }}}},
        };
        QFile mf(QDir::cleanPath(bundleDir + QStringLiteral("/manifest.json")));
        if (!mf.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Indented));
        mf.close();

        if (outTarPath) *outTarPath = tarPath;
        if (outSha256) *outSha256 = sha;
        return true;
    }

    static QString hostUnameArch() {
        QProcess p;
        p.start(QStringLiteral("uname"), {QStringLiteral("-m")});
        p.waitForFinished(3000);
        return QString::fromUtf8(p.readAllStandardOutput()).trimmed();
    }

private slots:
    // --- Step 3b-1: Remote workspace files, editor, search & git RPCs --------

    void remoteFsOperations() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-rfs-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString repo = dir.filePath(QStringLiteral("proj"));
        QVERIFY(QDir().mkpath(repo + QStringLiteral("/sub")));

        // Initialize a git repo so git ls-files / status / worktree can be tested remotely.
        QProcess gitInit;
        gitInit.setWorkingDirectory(repo);
        gitInit.start(QStringLiteral("git"), {QStringLiteral("init"), QStringLiteral("-q")});
        QVERIFY(gitInit.waitForFinished(5000) && gitInit.exitCode() == 0);

        const auto writeText = [](const QString& p, const QByteArray& data) {
            QFile f(p);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(f.write(data), data.size());
        };
        writeText(repo + QStringLiteral("/.gitignore"), "ignored.log\n");
        writeText(repo + QStringLiteral("/ignored.log"), "should-be-hidden\n");
        writeText(repo + QStringLiteral("/hello.txt"), "hello remote world\nsecond line\n");
        writeText(repo + QStringLiteral("/sub/nested.txt"), "nested needle here\n");
        writeText(repo + QStringLiteral("/bin.dat"), QByteArray("PNG\0\1\2\3binary", 13));

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY(remoteDaemon.listen());

        RemoteHostSpec spec;
        spec.name = QStringLiteral("remote-fs");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        QVERIFY2(transport.start(5000), qPrintable(transport.lastError()));
        DaemonPty::setRemoteTransport(&transport);

        // Attach control channel and verify Step 3b capabilities are advertised.
        DaemonControlClient ctrl;
        QVERIFY2(ctrl.attach(QString(), QString(), false, 5000), qPrintable(ctrl.lastError()));
        QVERIFY(ctrl.hasCapability(QStringLiteral("fs")));
        QVERIFY(ctrl.hasCapability(QStringLiteral("search")));
        QVERIFY(ctrl.hasCapability(QStringLiteral("git")));
        QVERIFY(ctrl.hasCapability(QStringLiteral("watch")));

        // Spawn a session in `repo` so `repo` is an allowed project root.
        DaemonPty pty;
        QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 30")},
                           repo, {}, 80, 24, 0, 0),
                 qPrintable(pty.lastError()));

        RemoteWorkspaceBackend backend(&transport, true);
        const auto cleanup = qScopeGuard([&] {
            backend.stop();
            pty.closeSession();
            ctrl.detach();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        });
        QVERIFY(backend.isRemote());
        QVERIFY(backend.isSupported());
        QVERIFY(backend.isConnected());

        // 1. list_dir + FileTreeModel (respects .gitignore via remote git ls-files).
        const workspace::ListDirResult listed = backend.listDir(repo, repo, false);
        QVERIFY2(listed.ok, qPrintable(listed.error));
        QVERIFY(!listed.entries.isEmpty());

        FileTreeModel tree;
        tree.setBackend(&backend);
        tree.setRoot(repo);
        tree.waitForIdle();
        QVERIFY(tree.rowOf(repo + QStringLiteral("/hello.txt")) >= 0);
        QVERIFY(tree.rowOf(repo + QStringLiteral("/sub")) >= 0);
        QCOMPARE(tree.rowOf(repo + QStringLiteral("/ignored.log")), -1);
        tree.expand(repo + QStringLiteral("/sub"));
        tree.waitForIdle();
        QVERIFY(tree.rowOf(repo + QStringLiteral("/sub/nested.txt")) >= 0);

        // 2. stat (existing & missing inside root).
        const workspace::StatResult stOk = backend.stat(repo, repo + QStringLiteral("/hello.txt"), true);
        QVERIFY(stOk.ok);
        QVERIFY(stOk.exists && stOk.isFile && !stOk.isDir);
        QCOMPARE(stOk.size, qint64(31));
        QVERIFY(!stOk.sha256.isEmpty());

        const workspace::StatResult stMissing = backend.stat(repo, repo + QStringLiteral("/nope.txt"), false);
        QVERIFY(stMissing.ok);
        QVERIFY(!stMissing.exists);

        // 3. read_file (text, binary, size limit).
        const workspace::ReadFileResult rf = backend.readFile(repo, repo + QStringLiteral("/hello.txt"));
        QVERIFY2(rf.ok, qPrintable(rf.error));
        QVERIFY(!rf.binary);
        QCOMPARE(rf.bytes, QByteArray("hello remote world\nsecond line\n"));

        const workspace::ReadFileResult rfBin = backend.readFile(repo, repo + QStringLiteral("/bin.dat"));
        QVERIFY(rfBin.ok);
        QVERIFY(rfBin.binary);
        QVERIFY(rfBin.bytes.isEmpty());

        const workspace::ReadFileResult rfTooBig = backend.readFile(repo, repo + QStringLiteral("/hello.txt"), 5);
        QVERIFY(!rfTooBig.ok);
        QCOMPARE(rfTooBig.code, QStringLiteral("too_large"));

        // 4. write_file + conflict detection + overwrite.
        workspace::WriteConflictCheck check;
        check.hasMtime = true;
        check.expectedMtimeMs = rf.mtimeMs;
        check.hasSize = true;
        check.expectedSize = rf.size;
        check.expectedSha256 = rf.sha256;

        const workspace::WriteFileResult wfOk =
            backend.writeFile(repo, repo + QStringLiteral("/hello.txt"), QByteArray("updated content\n"), check, false);
        QVERIFY2(wfOk.ok, qPrintable(wfOk.error));

        // External modification makes `wfOk` stamp stale -> conflict must be detected.
        writeText(repo + QStringLiteral("/hello.txt"), "external agent edit\n");
        workspace::WriteConflictCheck staleCheck;
        staleCheck.hasMtime = true;
        staleCheck.expectedMtimeMs = wfOk.mtimeMs;
        staleCheck.hasSize = true;
        staleCheck.expectedSize = wfOk.size;
        staleCheck.expectedSha256 = wfOk.sha256;

        const workspace::WriteFileResult wfConflict =
            backend.writeFile(repo, repo + QStringLiteral("/hello.txt"), QByteArray("clobber\n"), staleCheck, false);
        QVERIFY(!wfConflict.ok);
        QCOMPARE(wfConflict.code, QStringLiteral("conflict"));
        // External edit was not clobbered.
        const workspace::ReadFileResult afterConflict = backend.readFile(repo, repo + QStringLiteral("/hello.txt"));
        QVERIFY(afterConflict.ok);
        QCOMPARE(afterConflict.bytes, QByteArray("external agent edit\n"));

        // Overwrite succeeds explicitly.
        const workspace::WriteFileResult wfForce =
            backend.writeFile(repo, repo + QStringLiteral("/hello.txt"), QByteArray("forced save\n"), staleCheck, true);
        QVERIFY2(wfForce.ok, qPrintable(wfForce.error));

        // 5. search via SearchModel + cancellation.
        SearchModel searchModel;
        searchModel.setBackend(&backend);
        searchModel.setDirectory(repo);
        searchModel.setQuery(QStringLiteral("nested needle"));
        QSignalSpy searchDone(&searchModel, &SearchModel::finished);
        searchModel.searchNow();
        QVERIFY(searchDone.wait(5000));
        QCOMPARE(searchModel.rowCount(), 1);
        QCOMPARE(searchModel.data(searchModel.index(0), SearchModel::PathRole).toString(),
                 QFileInfo(repo + QStringLiteral("/sub/nested.txt")).canonicalFilePath());

        // Pre-cancelled search returns cancelled immediately.
        auto preCancel = std::make_shared<std::atomic<bool>>(true);
        const workspace::SearchResult cancelledSearch =
            backend.search(repo, repo, QStringLiteral("nested"), 100, 5000, preCancel);
        QVERIFY(!cancelledSearch.ok);
        QCOMPARE(cancelledSearch.code, QStringLiteral("cancelled"));

        // 6. git RPC: allowed subcommands succeed; unknown/disallowed rejected.
        const git::ProcessResult gitTop = backend.runGit(repo, {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
        QVERIFY2(gitTop.succeeded(), qPrintable(gitTop.err() + gitTop.startError));
        QCOMPARE(gitTop.out().trimmed(), QFileInfo(repo).canonicalFilePath());

        const git::ProcessResult gitWt =
            backend.runGit(repo, {QStringLiteral("-c"), QStringLiteral("core.fsmonitor=false"),
                                  QStringLiteral("worktree"), QStringLiteral("list"), QStringLiteral("--porcelain")});
        QVERIFY2(gitWt.succeeded(), qPrintable(gitWt.err() + gitWt.startError));
        QVERIFY(gitWt.out().contains(QStringLiteral("worktree ")));

        const git::ProcessResult gitBadCmd = backend.runGit(repo, {QStringLiteral("config"), QStringLiteral("--list")});
        QVERIFY(!gitBadCmd.started);
        QVERIFY(gitBadCmd.startError.contains(QStringLiteral("Disallowed git subcommand")));

        const git::ProcessResult gitBadFlag =
            backend.runGit(repo, {QStringLiteral("-c"), QStringLiteral("core.editor=id"), QStringLiteral("status")});
        QVERIFY(!gitBadFlag.started);
        QVERIFY(gitBadFlag.startError.contains(QStringLiteral("Disallowed git option")));

        // 7. Remote FsWatch pushes FsEvent on file creation.
        QStringList watchedEvents;
        const quint64 wid = backend.addWatch(workspace::WatchKind::Dir, repo, {repo},
                                             [&](const QStringList& paths) { watchedEvents << paths; });
        QVERIFY(wid != 0);
        // Give the watch add frame a moment to register on the daemon.
        QTest::qWait(150);
        writeText(repo + QStringLiteral("/watch_trigger.txt"), "ping\n");
        QTRY_VERIFY_WITH_TIMEOUT(!watchedEvents.isEmpty(), 3000);
        backend.removeWatch(wid);
    }

    void remoteFsPathSafety() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-rpath-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString repo = dir.filePath(QStringLiteral("proj"));
        const QString outside = dir.filePath(QStringLiteral("outside"));
        QVERIFY(QDir().mkpath(repo));
        QVERIFY(QDir().mkpath(outside));

        {
            QFile f(outside + QStringLiteral("/secret.txt"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("top-secret\n");
        }
        // Symlink inside `repo` pointing to `outside/secret.txt` and `outside` dir.
        QVERIFY(QFile::link(outside + QStringLiteral("/secret.txt"), repo + QStringLiteral("/escape_file")));
        QVERIFY(QFile::link(outside, repo + QStringLiteral("/escape_dir")));

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY(remoteDaemon.listen());

        RemoteHostSpec spec;
        spec.name = QStringLiteral("remote-safe");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        QVERIFY(transport.start(5000));
        DaemonPty::setRemoteTransport(&transport);

        // Spawn a shell in `repo` that immediately runs `cd /` so live cwd becomes `/`.
        // Allowed roots must stay pinned to spawnCwd (`repo`), NOT live cwd (`/`).
        DaemonPty pty;
        QByteArray out;
        connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
        QVERIFY(pty.start(QStringLiteral("/bin/sh"),
                          {QStringLiteral("-c"), QStringLiteral("cd / && echo moved && sleep 30")},
                          repo, {}, 80, 24, 0, 0));
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("moved"), 5000);

        RemoteWorkspaceBackend backend(&transport, true);
        const auto cleanup = qScopeGuard([&] {
            backend.stop();
            pty.closeSession();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        });

        // 1. `..` escape rejected.
        const workspace::ReadFileResult dotdot =
            backend.readFile(repo, repo + QStringLiteral("/../outside/secret.txt"));
        QVERIFY(!dotdot.ok);
        QCOMPARE(dotdot.code, QStringLiteral("path_escape"));

        // 2. Symlink escaping project root rejected on read, write, and stat.
        const workspace::ReadFileResult symRead = backend.readFile(repo, repo + QStringLiteral("/escape_file"));
        QVERIFY(!symRead.ok);
        QCOMPARE(symRead.code, QStringLiteral("path_escape"));

        const workspace::WriteFileResult symWrite =
            backend.writeFile(repo, repo + QStringLiteral("/escape_file"), QByteArray("pwn"), {}, true);
        QVERIFY(!symWrite.ok);
        QCOMPARE(symWrite.code, QStringLiteral("path_escape"));

        const workspace::StatResult symStat = backend.stat(repo, repo + QStringLiteral("/escape_file"));
        QVERIFY(!symStat.ok);
        QCOMPARE(symStat.code, QStringLiteral("path_escape"));

        // 3. Symlink to outside directory is not marked as expandable dir in list_dir.
        const workspace::ListDirResult listed = backend.listDir(repo, repo, false);
        QVERIFY(listed.ok);
        bool sawEscapeDir = false;
        for (const workspace::DirEntry& e : listed.entries) {
            if (e.name == QLatin1String("escape_dir")) {
                sawEscapeDir = true;
                QVERIFY(!e.isDir);
            }
        }
        QVERIFY(sawEscapeDir);

        // 4. Root outside session's spawnCwd (`outside` or `/`) rejected even after `cd /`.
        const workspace::ListDirResult outsideRoot = backend.listDir(outside, outside, false);
        QVERIFY(!outsideRoot.ok);
        QCOMPARE(outsideRoot.code, QStringLiteral("path_escape"));

        const workspace::ListDirResult slashRoot = backend.listDir(QStringLiteral("/"), QStringLiteral("/"), false);
        QVERIFY(!slashRoot.ok);
        QCOMPARE(slashRoot.code, QStringLiteral("path_escape"));
    }

    void remoteFsDisconnectAndReconnect() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-rdisc-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString repo = dir.filePath(QStringLiteral("proj"));
        QVERIFY(QDir().mkpath(repo));
        {
            QFile f(repo + QStringLiteral("/note.txt"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("initial remote note\n");
        }

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY(remoteDaemon.listen());

        RemoteHostSpec spec;
        spec.name = QStringLiteral("buildbox");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(15000);
        QVERIFY(transport.start(5000));
        DaemonPty::setRemoteTransport(&transport);

        DaemonPty pty;
        QVERIFY(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 30")},
                          repo, {}, 80, 24, 0, 0));

        RemoteWorkspaceBackend backend(&transport, true);
        const auto cleanup = qScopeGuard([&] {
            backend.stop();
            pty.closeSession();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        });
        FileTreeModel tree;
        tree.setBackend(&backend);
        tree.setRoot(repo);
        tree.waitForIdle();
        QCOMPARE(tree.rowCount(), 1);

        // Simulate disconnect by killing the bridge process (backoff holds it disconnected).
        QSignalSpy discSpy(&transport, &RemoteTransport::disconnected);
        const pid_t bridgePid = transport.transportPidForTest();
        QVERIFY(bridgePid > 0);
        ::kill(bridgePid, SIGKILL);
        QVERIFY(discSpy.wait(5000));
        QVERIFY(!backend.isConnected());

        // Write is refused immediately with clear non-em-dash message.
        const workspace::WriteFileResult wf =
            backend.writeFile(repo, repo + QStringLiteral("/note.txt"), QByteArray("offline edit\n"), {}, true);
        QVERIFY(!wf.ok);
        QCOMPARE(wf.code, QStringLiteral("disconnected"));
        QVERIFY(wf.error.contains(QStringLiteral("Disconnected from buildbox. Reconnect to save.")));
        QVERIFY(!wf.error.contains(QChar(0x2014)));

        // Refreshing the file tree while disconnected keeps the stale read-only view.
        tree.refresh();
        tree.waitForIdle();
        QCOMPARE(tree.rowCount(), 1);

        // Trigger immediate reconnect and verify operations resume cleanly.
        QSignalSpy reconnSpy(&backend, &WorkspaceBackend::reconnected);
        transport.reconnectNow();
        QVERIFY(reconnSpy.wait(5000));
        QVERIFY(backend.isConnected());

        const workspace::ReadFileResult rfAfter = backend.readFile(repo, repo + QStringLiteral("/note.txt"));
        QVERIFY2(rfAfter.ok, qPrintable(rfAfter.error));
        QCOMPARE(rfAfter.bytes, QByteArray("initial remote note\n"));
    }

    void remoteFsUnsupportedFallback() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-rold-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));

        TestDaemon oldDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                             cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        oldDaemon.setDisableFsCapabilitiesForTest(true);
        QVERIFY(oldDaemon.listen());

        RemoteHostSpec spec;
        spec.name = QStringLiteral("oldbox");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        QVERIFY(transport.start(5000));
        DaemonPty::setRemoteTransport(&transport);

        DaemonControlClient ctrl;
        QVERIFY(ctrl.attach(QString(), QString(), false, 5000));
        QVERIFY(!ctrl.hasCapability(QStringLiteral("fs")));

        // Even if constructed optimistically with supported=true, receiving
        // Error("unknown frame type") degrades cleanly to unsupported without disconnecting.
        RemoteWorkspaceBackend backend(&transport, true);
        const auto cleanup = qScopeGuard([&] {
            backend.stop();
            ctrl.detach();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        });
        const workspace::ListDirResult r = backend.listDir(dir.path(), dir.path(), false);
        QVERIFY(!r.ok);
        QCOMPARE(r.code, QStringLiteral("unsupported"));
        QVERIFY(!backend.isSupported());
        QVERIFY(transport.isConnected());
    }

    void localWorkspaceBackendRegression() {
        WorkspaceBackend::setCurrent(nullptr);
        WorkspaceBackend* local = WorkspaceBackend::current();
        QVERIFY(local != nullptr);
        QVERIFY(!local->isRemote());
        QVERIFY(local->isSupported());
        QVERIFY(local->isConnected());

        QTemporaryDir dir(QStringLiteral("/tmp/cd-lws-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString file = dir.filePath(QStringLiteral("a.txt"));

        const workspace::WriteFileResult wf = local->writeFile(dir.path(), file, QByteArray("local hello\n"));
        QVERIFY(wf.ok);

        const workspace::ReadFileResult rf = local->readFile(dir.path(), file);
        QVERIFY(rf.ok);
        QCOMPARE(rf.bytes, QByteArray("local hello\n"));

        FileTreeModel tree;
        tree.setRoot(dir.path());
        tree.waitForIdle();
        QCOMPARE(tree.rowCount(), 1);
        QCOMPARE(tree.data(tree.index(0), FileTreeModel::NameRole).toString(), QStringLiteral("a.txt"));
    }

    // --- Step 3b-2: Remote GitPanelModel, WorktreeModel, and gitwatch --------

    void remoteGitPanelWorktreesAndGitWatch() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-rgit-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString repo = dir.filePath(QStringLiteral("repo"));
        QVERIFY(QDir().mkpath(repo));

        const auto runLocalGit = [&](const QStringList& args) {
            QProcess p;
            p.setWorkingDirectory(repo);
            p.start(QStringLiteral("git"), args);
            QVERIFY2(p.waitForFinished(5000) && p.exitCode() == 0,
                     qPrintable(QString::fromUtf8(p.readAllStandardError())));
        };
        runLocalGit({QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("-b"), QStringLiteral("main")});
        runLocalGit({QStringLiteral("config"), QStringLiteral("user.email"), QStringLiteral("test@example.com")});
        runLocalGit({QStringLiteral("config"), QStringLiteral("user.name"), QStringLiteral("Test")});

        const auto writeText = [](const QString& p, const QByteArray& data) {
            QFile f(p);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(f.write(data), data.size());
        };
        writeText(repo + QStringLiteral("/hello.txt"), "initial\n");
        runLocalGit({QStringLiteral("add"), QStringLiteral("hello.txt")});
        runLocalGit({QStringLiteral("commit"), QStringLiteral("-q"), QStringLiteral("-m"), QStringLiteral("init")});
        // Create an untracked file and modify hello.txt.
        writeText(repo + QStringLiteral("/hello.txt"), "modified remotely\n");
        writeText(repo + QStringLiteral("/new.txt"), "brand new line\n");

        TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
        QVERIFY(remoteDaemon.listen());

        RemoteHostSpec spec;
        spec.name = QStringLiteral("gitbox");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(15000);
        QVERIFY(transport.start(5000));
        DaemonPty::setRemoteTransport(&transport);

        DaemonPty pty;
        QVERIFY(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 30")},
                          repo, {}, 80, 24, 0, 0));

        RemoteWorkspaceBackend backend(&transport, true);
        WorkspaceBackend::setCurrent(&backend);
        const auto restoreGuard = qScopeGuard([&] {
            WorkspaceBackend::setCurrent(nullptr);
            backend.stop();
            pty.closeSession();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        });

        // 1. Remote git::headAt (used by TerminalView::refreshBranch off the GUI thread)
        //    reads the remote repo's branch and worktree state, not the local disk.
        QFuture<git::HeadInfo> headFuture = QtConcurrent::run([repo] { return git::headAt(repo); });
        QTRY_VERIFY_WITH_TIMEOUT(headFuture.isFinished(), 5000);
        const git::HeadInfo remoteHead = headFuture.result();
        QCOMPARE(remoteHead.root, QFileInfo(repo).canonicalFilePath());
        QCOMPARE(remoteHead.branch, QStringLiteral("main"));
        QCOMPARE(remoteHead.linkedWorktree, false);

        // 2. GitPanelModel discovers repo, lists modified & untracked files, stages & commits remotely.
        GitPanelModel gitPanel;
        gitPanel.setPanelVisible(true);
        gitPanel.setDirectory(repo);
        QTRY_COMPARE_WITH_TIMEOUT(gitPanel.repositoryRoot(), QFileInfo(repo).canonicalFilePath(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(gitPanel.files().size(), 2, 5000);
        QCOMPARE(gitPanel.branch(), QStringLiteral("main"));

        // 2. Remote untrackedFileDiff reads the remote file through WorkspaceBackend.
        const auto untrackedDiff = git::Service().untrackedFileDiff(QStringLiteral("new.txt"), gitPanel.repositoryRoot());
        QVERIFY2(untrackedDiff.ok(), qPrintable(untrackedDiff.error.message()));
        QVERIFY(untrackedDiff->contains(QStringLiteral("+brand new line")));

        // 3. Stage and commit remotely via GitPanelModel.
        gitPanel.stage(QStringLiteral("hello.txt"));
        QTRY_COMPARE_WITH_TIMEOUT(gitPanel.stagedCount(), 1, 5000);
        QSignalSpy commitSpy(&gitPanel, &GitPanelModel::committed);
        gitPanel.commit(QStringLiteral("remote commit"));
        QVERIFY(commitSpy.wait(5000));
        QTRY_COMPARE_WITH_TIMEOUT(gitPanel.files().size(), 1, 5000);  // only new.txt remains

        // 4. WorktreeModel lists remote worktrees asynchronously.
        WorktreeModel wtModel;
        wtModel.refresh(repo);
        QTRY_COMPARE_WITH_TIMEOUT(wtModel.worktrees().size(), 1, 5000);
        QCOMPARE(wtModel.worktrees().first().toMap().value(QStringLiteral("branch")).toString(), QStringLiteral("main"));

        // 5. Remote gitwatch::RepositoryWatcher forwards remote fs changes via FsEvent.
        gitwatch::RepositoryWatcher watcher(nullptr, 50, 50);
        QSignalSpy watchSpy(&watcher, &gitwatch::RepositoryWatcher::changed);
        watcher.watchStatus(gitPanel.repositoryRoot());
        QVERIFY(watcher.isWatching());
        // Wait briefly for cortlandd's RepositoryWatcher initial walk to finish.
        QTest::qWait(350);
        writeText(repo + QStringLiteral("/watch_git.txt"), "trigger\n");
        QVERIFY(watchSpy.wait(4000));
        watcher.stop();

        // 6. Disconnected mutation is refused immediately with no em dash.
        QSignalSpy discSpy(&transport, &RemoteTransport::disconnected);
        const pid_t bridgePid = transport.transportPidForTest();
        QVERIFY(bridgePid > 0);
        ::kill(bridgePid, SIGKILL);
        QVERIFY(discSpy.wait(5000));

        QSignalSpy opSpy(&gitPanel, &GitPanelModel::operationFinished);
        gitPanel.stage(QStringLiteral("new.txt"));
        QCOMPARE(opSpy.count(), 1);
        QCOMPARE(opSpy.first().at(1).toBool(), false);
        const QString errMsg = opSpy.first().at(2).toString();
        QVERIFY(errMsg.contains(QStringLiteral("Disconnected from gitbox")));
        QVERIFY(!errMsg.contains(QChar(0x2014)));
    }

    void remotePolishReadOnlySearchAndMissingGit() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        const QString grepBin = QStandardPaths::findExecutable(QStringLiteral("grep"));
        QVERIFY2(!grepBin.isEmpty(), "grep not found on PATH");
        const QString gitBin = QStandardPaths::findExecutable(QStringLiteral("git"));
        QVERIFY2(!gitBin.isEmpty(), "git not found on PATH");
        const QString sleepBin = QStandardPaths::findExecutable(QStringLiteral("sleep"));
        QVERIFY2(!sleepBin.isEmpty(), "sleep not found on PATH");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-rpol-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeBin = dir.filePath(QStringLiteral("bin"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeBin));

        // Put only grep and sleep in fakeBin (no rg, no git) so the daemon simulates a minimal remote host.
        QVERIFY(QFile::link(grepBin, fakeBin + QStringLiteral("/grep")));
        QVERIFY(QFile::link(sleepBin, fakeBin + QStringLiteral("/sleep")));

        // Create a writable file, a read-only file, and a .git/HEAD to verify branch stays empty.
        const QString rwFile = fakeHome + QStringLiteral("/writable.txt");
        const QString roFile = fakeHome + QStringLiteral("/readonly.txt");
        {
            QFile f(rwFile);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("hello writable\n");
        }
        {
            QFile f(roFile);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("hello readonly\n");
        }
        QVERIFY(QFile::setPermissions(roFile, QFileDevice::ReadOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther));
        QVERIFY(QDir().mkpath(fakeHome + QStringLiteral("/.git")));
        {
            QFile f(fakeHome + QStringLiteral("/.git/HEAD"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("ref: refs/heads/main\n");
        }

        // Launch a standalone cortlandd with restricted PATH (no rg, no git) and HOME = fakeHome.
        QProcess daemon;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("PATH"), fakeBin);
        env.insert(QStringLiteral("HOME"), fakeHome);
        daemon.setProcessEnvironment(env);
        daemon.start(daemonBin, {QStringLiteral("--socket"), remoteSock, QStringLiteral("--control-socket"), remoteCtrl,
                                 QStringLiteral("--idle-timeout"), QStringLiteral("30000"),
                                 QStringLiteral("--no-linger-check")});
        QVERIFY2(daemon.waitForStarted(5000), "failed to start restricted cortlandd");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(remoteSock), 5000);

        RemoteHostSpec spec;
        spec.name = QStringLiteral("ubuntubox");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(15000);
        QVERIFY(transport.start(5000));
        DaemonPty::setRemoteTransport(&transport);

        DaemonPty pty;
        QVERIFY(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 30")},
                          fakeHome, {}, 80, 24, 0, 0));

        RemoteWorkspaceBackend backend(&transport, true);
        WorkspaceBackend::setCurrent(&backend);
        const auto cleanup = qScopeGuard([&] {
            QFile::setPermissions(roFile, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup |
                                              QFileDevice::ReadOther);
            WorkspaceBackend::setCurrent(nullptr);
            backend.stop();
            pty.closeSession();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
            if (daemon.state() != QProcess::NotRunning) {
                daemon.terminate();
                if (!daemon.waitForFinished(3000)) {
                    daemon.kill();
                    daemon.waitForFinished(1000);
                }
            }
        });

        // 1. Remote read_file / stat report writable accurately via access(W_OK).
        // Root can write a file with no write bits (CI runs as root in a
        // container), so there the read-only file is rightly writable.
        const bool asRoot = ::geteuid() == 0;
        const workspace::StatResult roStat = backend.stat(fakeHome, roFile);
        QVERIFY2(roStat.ok, qPrintable(roStat.error));
        QVERIFY(roStat.exists);
        QCOMPARE(roStat.writable, asRoot);

        const workspace::ReadFileResult roRead = backend.readFile(fakeHome, roFile);
        QVERIFY2(roRead.ok, qPrintable(roRead.error));
        QCOMPARE(roRead.writable, asRoot);
        QCOMPARE(roRead.bytes, QByteArray("hello readonly\n"));

        const workspace::ReadFileResult rwRead = backend.readFile(fakeHome, rwFile);
        QVERIFY2(rwRead.ok, qPrintable(rwRead.error));
        QVERIFY(rwRead.writable);

        // 2. Remote broad-root search without rg names the host.
        SearchModel searchModel;
        searchModel.setBackend(&backend);
        searchModel.setDirectory(fakeHome);
        searchModel.setQuery(QStringLiteral("hello"));
        QSignalSpy searchDone(&searchModel, &SearchModel::finished);
        searchModel.searchNow();
        QVERIFY(searchDone.wait(5000));
        QCOMPARE(searchModel.status(), QStringLiteral("Install ripgrep on ubuntubox to search your home folder"));
        QVERIFY(!searchModel.status().contains(QChar(0x2014)));

        // 3. Missing git: detected once, cached, shown plainly in GitPanelModel and WorktreeModel;
        //    branch labels stay empty; rechecked on reconnect.
        GitPanelModel gitPanel;
        gitPanel.setPanelVisible(true);
        gitPanel.setDirectory(fakeHome);
        QTRY_VERIFY_WITH_TIMEOUT(backend.gitMissing(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(gitPanel.gitMissingMessage(), QStringLiteral("git isn't installed on ubuntubox"),
                                  3000);
        QVERIFY(gitPanel.error().isEmpty());
        QVERIFY(gitPanel.repositoryRoot().isEmpty());

        WorktreeModel wtModel;
        wtModel.refresh(fakeHome);
        QCOMPARE(wtModel.gitMissingMessage(), QStringLiteral("git isn't installed on ubuntubox"));
        QVERIFY(wtModel.repositoryRoot().isEmpty());
        QVERIFY(wtModel.message().isEmpty());

        // Branch labels stay empty once git is detected missing.
        QFuture<git::HeadInfo> headFuture = QtConcurrent::run([fakeHome] { return git::headAt(fakeHome); });
        QTRY_VERIFY_WITH_TIMEOUT(headFuture.isFinished(), 5000);
        QVERIFY(headFuture.result().branch.isEmpty());

        // Cached runGit returns immediately with gitMissing == true.
        const git::ProcessResult cachedRes = backend.runGit(fakeHome, {QStringLiteral("status")});
        QVERIFY(!cachedRes.started);
        QVERIFY(cachedRes.gitMissing);
        QCOMPARE(cachedRes.startError, QStringLiteral("git isn't installed on ubuntubox"));

        // Install git into fakeBin and reconnect: gitMissing resets and rechecks.
        QVERIFY(QFile::link(gitBin, fakeBin + QStringLiteral("/git")));
        QSignalSpy discSpy(&transport, &RemoteTransport::disconnected);
        const pid_t bridgePid = transport.transportPidForTest();
        QVERIFY(bridgePid > 0);
        ::kill(bridgePid, SIGKILL);
        QVERIFY(discSpy.wait(5000));

        QSignalSpy reconnSpy(&backend, &WorkspaceBackend::reconnected);
        transport.reconnectNow();
        QVERIFY(reconnSpy.wait(5000));
        QVERIFY(!backend.gitMissing());

        const git::ProcessResult afterReconn =
            backend.runGit(fakeHome, {QStringLiteral("rev-parse"), QStringLiteral("--show-toplevel")});
        QVERIFY2(afterReconn.started, qPrintable(afterReconn.startError));
        QVERIFY(!afterReconn.gitMissing);
    }

    void remoteAttachReportsMissingToolsOutsideRepo() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3b-tools-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeBin = dir.filePath(QStringLiteral("bin"));
        const QString remoteSock = dir.filePath(QStringLiteral("remote.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("remote-ctrl.sock"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeBin));

        const QString shBin = QStandardPaths::findExecutable(QStringLiteral("sh"));
        const QString gitBin = QStandardPaths::findExecutable(QStringLiteral("git"));
        QVERIFY(!shBin.isEmpty());
        QVERIFY(!gitBin.isEmpty());
        QVERIFY(QFile::link(shBin, fakeBin + QStringLiteral("/sh")));

        // Standalone cortlandd with restricted PATH (no git, no rg) and non-repo HOME.
        QProcess daemon;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("PATH"), fakeBin);
        env.insert(QStringLiteral("HOME"), fakeHome);
        daemon.setProcessEnvironment(env);
        daemon.start(daemonBin, {QStringLiteral("--socket"), remoteSock, QStringLiteral("--control-socket"), remoteCtrl,
                                 QStringLiteral("--idle-timeout"), QStringLiteral("30000"),
                                 QStringLiteral("--no-linger-check")});
        QVERIFY2(daemon.waitForStarted(5000), "failed to start restricted cortlandd");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(remoteSock), 5000);

        RemoteHostSpec spec;
        spec.name = QStringLiteral("ubuntubox");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        QVERIFY(transport.start(5000));
        DaemonPty::setRemoteTransport(&transport);

        DaemonControlClient control;
        RemoteWorkspaceBackend backend(&transport, true);
        WorkspaceBackend::setCurrent(&backend);
        const auto cleanup = qScopeGuard([&] {
            control.detach();
            WorkspaceBackend::setCurrent(nullptr);
            backend.stop();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
            if (daemon.state() != QProcess::NotRunning) {
                daemon.terminate();
                if (!daemon.waitForFinished(3000)) {
                    daemon.kill();
                    daemon.waitForFinished(1000);
                }
            }
        });

        QVERIFY2(control.attach(QString(), QString(), false, 5000), qPrintable(control.lastError()));
        QVERIFY(control.hasCapability(QStringLiteral("fs")));
        QVERIFY(control.hasCapability(QStringLiteral("search")));
        QVERIFY(control.hasCapability(QStringLiteral("watch")));
        QVERIFY(!control.hasCapability(QStringLiteral("git")));
        QVERIFY(control.tools().contains(QStringLiteral("git")));
        QVERIFY(control.tools().contains(QStringLiteral("rg")));
        QCOMPARE(control.hasTool(QStringLiteral("git")), false);
        QCOMPARE(control.hasTool(QStringLiteral("rg")), false);

        backend.applyCapabilities(control.capabilities(), control.tools());
        QVERIFY(backend.gitMissing());

        // Outside any git repository (and before any git RPC is issued), GitPanelModel and
        // WorktreeModel immediately show "git isn't installed on ubuntubox".
        GitPanelModel gitPanel;
        QCOMPARE(gitPanel.gitMissingMessage(), QStringLiteral("git isn't installed on ubuntubox"));
        QVERIFY(gitPanel.repositoryRoot().isEmpty());
        gitPanel.setDirectory(fakeHome);
        QCOMPARE(gitPanel.gitMissingMessage(), QStringLiteral("git isn't installed on ubuntubox"));

        WorktreeModel wtModel;
        QCOMPARE(wtModel.gitMissingMessage(), QStringLiteral("git isn't installed on ubuntubox"));
        QVERIFY(wtModel.repositoryRoot().isEmpty());
        wtModel.refresh(fakeHome);
        QCOMPARE(wtModel.gitMissingMessage(), QStringLiteral("git isn't installed on ubuntubox"));

        // Installing git on PATH and reattaching clears gitMissing.
        QVERIFY(QFile::link(gitBin, fakeBin + QStringLiteral("/git")));
        control.detach();
        QVERIFY2(control.attach(QString(), QString(), false, 5000), qPrintable(control.lastError()));
        QVERIFY(control.hasCapability(QStringLiteral("git")));
        QCOMPARE(control.hasTool(QStringLiteral("git")), true);
        backend.applyCapabilities(control.capabilities(), control.tools());
        QVERIFY(!backend.gitMissing());
        QVERIFY(gitPanel.gitMissingMessage().isEmpty());
        QVERIFY(wtModel.gitMissingMessage().isEmpty());
    }

    void remoteInstallRefusesBuildIdMismatchAndVerifiesTakeover() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3c-buildid-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString bundleStale = dir.filePath(QStringLiteral("bundle-stale"));
        const QString bundleMismatch = dir.filePath(QStringLiteral("bundle-mismatch"));
        const QString auditLog = dir.filePath(QStringLiteral("remote-install.log"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeRuntime));

        const QString arch = hostUnameArch();
        QVERIFY(createTestBundle(bundleStale, daemonBin, arch, QStringLiteral("0.1.0"),
                                 QStringLiteral("0.1.0-stale-pkg")));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("simhost");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("simhost");

        // Case A: Dev/override manifest buildId differs from window's local buildId -> refused before upload.
        {
            bool sshCalledForUpload = false;
            RemoteInstaller installer;
            auto baseSsh = makeFakeSsh(fakeHome, fakeRuntime);
            installer.setSshExec([&](const QString& h, const QString& cmd, const QByteArray& in, int t) {
                if (!in.isEmpty()) sshCalledForUpload = true;
                return baseSsh(h, cmd, in, t);
            });
            installer.setBundleDirOverride(bundleStale);
            installer.setAuditLogPathOverride(auditLog);
            installer.setLocalBuildIdOverride(QStringLiteral("0.1.0-window-new"));

            const auto pr = installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-window-new"));
            QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::NeedsInstall);
            const auto res = installer.installOrUpdate(spec, pr.tarball, /*isUpdate=*/false);
            QVERIFY(!res.ok);
            QVERIFY(!sshCalledForUpload);
            QCOMPARE(res.error,
                     QStringLiteral("The cortlandd package (0.1.0-stale-pkg) doesn't match this Cortland "
                                    "(0.1.0-window-new). Rebuild it with bin/package-cortlandd."));
            QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/current")));

            QFile lf(auditLog);
            QVERIFY(lf.open(QIODevice::ReadOnly));
            const QList<QByteArray> lines = lf.readAll().trimmed().split('\n');
            QVERIFY(!lines.isEmpty());
            const QJsonObject last = QJsonDocument::fromJson(lines.last()).object();
            QCOMPARE(last.value(QStringLiteral("ok")).toBool(true), false);
            QVERIFY(last.value(QStringLiteral("error")).toString().contains(QStringLiteral("0.1.0-stale-pkg")));
        }

        // Case B: Official release manifest with mismatched buildId -> same refusal before upload.
        {
            bool sshCalledForUpload = false;
            RemoteInstaller installer;
            auto baseSsh = makeFakeSsh(fakeHome, fakeRuntime);
            installer.setSshExec([&](const QString& h, const QString& cmd, const QByteArray& in, int t) {
                if (!in.isEmpty()) sshCalledForUpload = true;
                return baseSsh(h, cmd, in, t);
            });
            installer.setBundleDirOverride(bundleStale);
            installer.setAuditLogPathOverride(auditLog);
            installer.setLocalBuildIdOverride(QStringLiteral("0.1.0-window-new"));

            auto pr = installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-window-new"));
            pr.tarball.official = true;
            const auto res = installer.installOrUpdate(spec, pr.tarball, /*isUpdate=*/true, QStringLiteral("0.1.0"));
            QVERIFY(!res.ok);
            QVERIFY(!sshCalledForUpload);
            QCOMPARE(res.error,
                     QStringLiteral("The cortlandd package (0.1.0-stale-pkg) doesn't match this Cortland "
                                    "(0.1.0-window-new). Rebuild it with bin/package-cortlandd."));
        }

        // Case C: Manifest buildId matches window's expected buildId, but after --takeover-detached
        // the remote daemon answers with an old/different buildId -> visible failure, not success.
        {
            QVERIFY(createTestBundle(bundleMismatch, daemonBin, arch, QStringLiteral("0.1.1"),
                                     QStringLiteral("0.1.1-wrong-binary")));
            // Rewrite manifest.json so manifest claims "0.1.1-expected" while the bundled binary
            // actually reports "0.1.1-wrong-binary" on --build-id and --takeover-detached.
            const QString manifestPath = bundleMismatch + QStringLiteral("/manifest.json");
            QFile mf(manifestPath);
            QVERIFY(mf.open(QIODevice::ReadOnly));
            QJsonObject obj = QJsonDocument::fromJson(mf.readAll()).object();
            mf.close();
            obj[QStringLiteral("buildId")] = QStringLiteral("0.1.1-expected");
            QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            mf.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
            mf.close();

            RemoteInstaller installer;
            installer.setSshExec(makeFakeSsh(fakeHome, fakeRuntime));
            installer.setBundleDirOverride(bundleMismatch);
            installer.setAuditLogPathOverride(auditLog);
            installer.setLocalBuildIdOverride(QStringLiteral("0.1.1-expected"));

            const auto pr = installer.probe(spec, QStringLiteral("0.1.1"), QStringLiteral("0.1.1-expected"));
            QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::NeedsInstall);
            const auto res = installer.installOrUpdate(spec, pr.tarball, /*isUpdate=*/true, QStringLiteral("0.1.0"));
            QVERIFY(!res.ok);
            QVERIFY2(res.error.contains(QStringLiteral("0.1.1-wrong-binary")), qPrintable(res.error));
            QVERIFY2(res.error.contains(QStringLiteral("0.1.1-expected")), qPrintable(res.error));
            QVERIFY(!res.error.contains(QChar(0x2014)));

            // Clean up any daemon started by the takeover attempt in fakeRuntime.
            const QString remoteSock = fakeRuntime + QStringLiteral("/cortland/cortlandd.sock");
            if (QFileInfo::exists(remoteSock)) {
                QProcess::execute(daemonBin, {QStringLiteral("--socket"), remoteSock, QStringLiteral("--stop")});
            }
        }
    }

    void replayStateAttachAndRemoteReconnect() {
        // 1. Local attach & attachAsync: isReplaying() is true while replay chunks
        //    arrive, clears on ReplayDone, and user writes during replay reach the PTY.
        {
            QTemporaryDir dir(QStringLiteral("/tmp/cd-replay-local-XXXXXX"));
            QVERIFY(dir.isValid());
            const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));

            TestDaemon daemon(sock);
            QVERIFY(daemon.listen());
            DaemonPty::setSocketPathOverride(sock);

            QString sid;
            {
                DaemonPty first;
                QByteArray out;
                connect(&first, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
                QVERIFY2(first.start(QStringLiteral("/bin/sh"),
                                     {QStringLiteral("-c"),
                                      QStringLiteral("printf 'REPLAY_LOCAL_Q\\033[6n\\033[c\\n'; stty -echo; cat")},
                                     dir.path(), {}, 80, 24, 0, 0),
                         qPrintable(first.lastError()));
                QVERIFY(!first.isReplaying());
                sid = first.sessionId();
                QTRY_VERIFY_WITH_TIMEOUT(out.contains("REPLAY_LOCAL_Q"), 3000);
                // Detach without closing session.
            }

            {
                DaemonPty reattached;
                bool sawReplayMarkerWhileReplaying = false;
                QByteArray liveOut;
                connect(&reattached, &PtyBackend::output, this, [&](const QByteArray& d) {
                    if (reattached.isReplaying() && d.contains("REPLAY_LOCAL_Q"))
                        sawReplayMarkerWhileReplaying = true;
                    liveOut.append(d);
                });
                QSignalSpy replaySpy(&reattached, &DaemonPty::replayDone);

                QVERIFY2(reattached.attach(sid, 80, 24, 0, 0), qPrintable(reattached.lastError()));
                QVERIFY(reattached.isReplaying());
                // Write typed input while replaying; must still reach the PTY.
                reattached.write("TYPED_DURING_LOCAL_REPLAY\n");

                QTRY_VERIFY_WITH_TIMEOUT(replaySpy.count() == 1, 3000);
                QVERIFY(!reattached.isReplaying());
                QVERIFY(sawReplayMarkerWhileReplaying);
                QTRY_VERIFY_WITH_TIMEOUT(liveOut.contains("TYPED_DURING_LOCAL_REPLAY"), 3000);

                reattached.closeSession();
            }
            DaemonPty::setSocketPathOverride({});
        }

        // 2. Remote reconnect-with-replay: isReplaying() is true on reconnectedWithReplay
        //    and during replayed output chunks, then clears on ReplayDone.
        {
            const QString daemonBin =
                QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
            QVERIFY2(QFileInfo::exists(daemonBin), qPrintable(daemonBin));

            QTemporaryDir dir(QStringLiteral("/tmp/cd-replay-remote-XXXXXX"));
            QVERIFY(dir.isValid());
            const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
            const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));

            TestDaemon remoteDaemon(remoteSock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                    cortlandd::kMaxRetainedExitedSessions, remoteCtrl);
            QVERIFY(remoteDaemon.listen());

            RemoteHostSpec spec;
            spec.name = QStringLiteral("test-remote-replay");
            spec.transport = QStringLiteral("command");
            spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                            QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

            RemoteTransport transport(spec);
            transport.setBackoffInitialMsForTest(50);
            QString startErr;
            QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
            DaemonPty::setRemoteTransport(&transport);
            const auto cleanup = qScopeGuard([&] {
                DaemonPty::setRemoteTransport(nullptr);
                transport.stop();
            });

            DaemonPty pty;
            QByteArray received;
            bool replayingOnReconnectSignal = false;
            bool sawRemoteReplayChunkWhileReplaying = false;
            connect(&pty, &DaemonPty::reconnectedWithReplay, this, [&] {
                replayingOnReconnectSignal = pty.isReplaying();
            });
            connect(&pty, &PtyBackend::output, this, [&](const QByteArray& chunk) {
                if (pty.isReplaying() && chunk.contains("REMOTE_REPLAY_QUERY"))
                    sawRemoteReplayChunkWhileReplaying = true;
                received.append(chunk);
            });
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"),
                               {QStringLiteral("-c"),
                                QStringLiteral("printf 'REMOTE_REPLAY_QUERY\\033[6n\\n'; stty -echo; cat")},
                               dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            QVERIFY(!pty.isReplaying());
            QTRY_VERIFY_WITH_TIMEOUT(received.contains("REMOTE_REPLAY_QUERY"), 5000);

            QSignalSpy disconnectedSpy(&transport, &RemoteTransport::disconnected);
            QSignalSpy ptyReconnectedSpy(&pty, &DaemonPty::reconnectedWithReplay);
            QSignalSpy replayDoneSpy(&pty, &DaemonPty::replayDone);

            const pid_t bridgePid = transport.transportPidForTest();
            QVERIFY(bridgePid > 0);
            ::kill(bridgePid, SIGKILL);

            QTRY_VERIFY_WITH_TIMEOUT(disconnectedSpy.count() >= 1, 3000);
            QTRY_VERIFY_WITH_TIMEOUT(ptyReconnectedSpy.count() >= 1, 5000);
            QTRY_VERIFY_WITH_TIMEOUT(replayDoneSpy.count() >= 1, 5000);

            QVERIFY(replayingOnReconnectSignal);
            QVERIFY(sawRemoteReplayChunkWhileReplaying);
            QVERIFY(!pty.isReplaying());

            received.clear();
            pty.write("after-remote-replay\n");
            QTRY_VERIFY_WITH_TIMEOUT(received.contains("after-remote-replay"), 5000);

            pty.closeSession();
        }
    }

    void remoteGitRecoversWithoutReconnectAndFollowsNewRepo() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        const QString gitBin = QStandardPaths::findExecutable(QStringLiteral("git"));
        QVERIFY2(!gitBin.isEmpty(), "git not found on PATH");
        const QString sleepBin = QStandardPaths::findExecutable(QStringLiteral("sleep"));
        QVERIFY2(!sleepBin.isEmpty(), "sleep not found on PATH");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-rgit-rec-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeBin = dir.filePath(QStringLiteral("bin"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeBin));
        QVERIFY(QFile::link(sleepBin, fakeBin + QStringLiteral("/sleep")));

        // Start a standalone cortlandd with restricted PATH (no git yet).
        QProcess daemon;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("PATH"), fakeBin);
        env.insert(QStringLiteral("HOME"), fakeHome);
        daemon.setProcessEnvironment(env);
        daemon.start(daemonBin, {QStringLiteral("--socket"), remoteSock, QStringLiteral("--control-socket"), remoteCtrl,
                                 QStringLiteral("--idle-timeout"), QStringLiteral("30000"),
                                 QStringLiteral("--no-linger-check")});
        QVERIFY2(daemon.waitForStarted(5000), "failed to start restricted cortlandd");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(remoteSock), 5000);

        RemoteHostSpec spec;
        spec.name = QStringLiteral("gitbox");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(15000);
        QVERIFY(transport.start(5000));
        QSignalSpy disconnectedSpy(&transport, &RemoteTransport::disconnected);
        DaemonPty::setRemoteTransport(&transport);

        DaemonControlClient control;
        QVERIFY2(control.attach({}, {}, false, 3000), qPrintable(control.lastError()));

        DaemonPty pty;
        QVERIFY(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 30")},
                          fakeHome, {}, 80, 24, 0, 0));

        RemoteWorkspaceBackend backend(&transport, true);
        backend.applyCapabilities(control.capabilities(), control.tools());
        WorkspaceBackend::setCurrent(&backend);
        const auto cleanup = qScopeGuard([&] {
            WorkspaceBackend::setCurrent(nullptr);
            backend.stop();
            pty.closeSession();
            control.detach();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
            daemon.terminate();
            if (!daemon.waitForFinished(3000)) {
                daemon.kill();
                daemon.waitForFinished(2000);
            }
        });

        QVERIFY(backend.gitMissing());

        GitPanelModel gitModel;
        gitModel.setDirectory(fakeHome);
        gitModel.setPanelVisible(true);
        QVERIFY2(gitModel.gitMissingMessage().contains(QStringLiteral("git isn't installed")),
                 qPrintable(gitModel.gitMissingMessage()));
        QVERIFY(gitModel.repositoryRoot().isEmpty());

        // 1. Install git onto the daemon's PATH mid-connection (no reconnect).
        QVERIFY(QFile::link(gitBin, fakeBin + QStringLiteral("/git")));
        QSignalSpy gitMissingSpy(&backend, &WorkspaceBackend::gitMissingChanged);
        gitModel.onPromptReturned(fakeHome);
        QTRY_VERIFY_WITH_TIMEOUT(gitMissingSpy.count() >= 1 && !backend.gitMissing(), 5000);
        QVERIFY(gitModel.gitMissingMessage().isEmpty());
        QCOMPARE(disconnectedSpy.count(), 0);

        // 2. Run `git init` + stage a file in cwd -> panel picks up the repo and staged file without reconnect.
        auto runLocalGit = [&](const QString& cwd, const QStringList& args) {
            QProcess p;
            p.setWorkingDirectory(cwd);
            p.start(gitBin, args);
            QVERIFY(p.waitForFinished(5000));
            QCOMPARE(p.exitCode(), 0);
        };
        runLocalGit(fakeHome, {QStringLiteral("init")});
        {
            QFile f(fakeHome + QStringLiteral("/staged.txt"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("hello staged\n");
        }
        runLocalGit(fakeHome, {QStringLiteral("add"), QStringLiteral("staged.txt")});

        gitModel.onPromptReturned(fakeHome);
        const QString canonHome = QFileInfo(fakeHome).canonicalFilePath();
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.repositoryRoot(), canonHome, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.stagedCount(), 1, 5000);
        bool foundStaged = false;
        for (const QVariant& v : gitModel.files()) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("path")).toString() == QStringLiteral("staged.txt") &&
                m.value(QStringLiteral("staged")).toBool()) {
                foundStaged = true;
            }
        }
        QVERIFY(foundStaged);

        // 3. `cd` into a second repo under cwd -> panel follows without reconnect.
        const QString repo2 = fakeHome + QStringLiteral("/repo2");
        QVERIFY(QDir().mkpath(repo2));
        runLocalGit(repo2, {QStringLiteral("init")});
        {
            QFile f(repo2 + QStringLiteral("/second.txt"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("hello second\n");
        }
        runLocalGit(repo2, {QStringLiteral("add"), QStringLiteral("second.txt")});

        gitModel.onPromptReturned(repo2);
        const QString canonRepo2 = QFileInfo(repo2).canonicalFilePath();
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.repositoryRoot(), canonRepo2, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.stagedCount(), 1, 5000);
        bool foundSecond = false;
        for (const QVariant& v : gitModel.files()) {
            const QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("path")).toString() == QStringLiteral("second.txt") &&
                m.value(QStringLiteral("staged")).toBool()) {
                foundSecond = true;
            }
        }
        QVERIFY(foundSecond);
        QCOMPARE(disconnectedSpy.count(), 0);
    }

    void remoteGitPanelFollowsNewRepoAndNonRepoFromRealBash() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        const QString bashBin = QStandardPaths::findExecutable(QStringLiteral("bash"));
        QVERIFY2(!bashBin.isEmpty(), "bash not found on PATH");
        const QString gitBin = QStandardPaths::findExecutable(QStringLiteral("git"));
        QVERIFY2(!gitBin.isEmpty(), "git not found on PATH");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-rgit-bash-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        QVERIFY(QDir().mkpath(fakeHome));

        // Start a standalone cortlandd with a fresh HOME (as on a real remote
        // host where only cortlandd runs, never the local GUI).
        QProcess daemon;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), fakeHome);
        env.insert(QStringLiteral("SHELL"), bashBin);
        daemon.setProcessEnvironment(env);
        daemon.start(daemonBin, {QStringLiteral("--socket"), remoteSock, QStringLiteral("--control-socket"), remoteCtrl,
                                 QStringLiteral("--idle-timeout"), QStringLiteral("30000"),
                                 QStringLiteral("--no-linger-check"), QStringLiteral("--remote-managed")});
        QVERIFY2(daemon.waitForStarted(5000), "failed to start cortlandd");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(remoteSock), 5000);
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/shell-integration/cortland.bash")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.config/cortland")));

        RemoteHostSpec spec;
        spec.name = QStringLiteral("gitbox-bash");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(15000);
        QVERIFY(transport.start(5000));
        DaemonPty::setRemoteTransport(&transport);

        DaemonControlClient control;
        QVERIFY2(control.attach({}, {}, false, 3000), qPrintable(control.lastError()));

        RemoteWorkspaceBackend backend(&transport, true);
        backend.applyCapabilities(control.capabilities(), control.tools());
        WorkspaceBackend::setCurrent(&backend);

        // Mirror TerminalView + Main.qml + GitPanel.qml:
        // - OSC 7 (pwdChanged) -> workingDirectoryChanged -> gitModel.setDirectory(cwd)
        // - OSC 133;A/D (semanticPrompt) -> promptReturned -> gitModel.onPromptReturned(cwd)
        struct VtHarness {
            GhosttyTerminal term = nullptr;
            QString oscDirectory;
            QString startDirectory;
            GitPanelModel* gitModel = nullptr;
            int promptCount = 0;
            int pwdCount = 0;

            QString workingDirectory() const {
                return !oscDirectory.isEmpty() ? oscDirectory : startDirectory;
            }

            static void onPwd(GhosttyTerminal t, void* self) {
                auto* h = static_cast<VtHarness*>(self);
                GhosttyString s{};
                if (ghostty_terminal_get(t, GHOSTTY_TERMINAL_DATA_PWD, &s) != GHOSTTY_SUCCESS || !s.ptr || s.len == 0)
                    return;
                const QString url = QString::fromUtf8(reinterpret_cast<const char*>(s.ptr), qsizetype(s.len));
                const QUrl parsed(url);
                const QString path = parsed.scheme() == QLatin1String("file") ? parsed.path(QUrl::FullyDecoded) : QString();
                if (path.isEmpty() || path == h->oscDirectory) return;
                h->oscDirectory = path;
                ++h->pwdCount;
                if (h->gitModel) h->gitModel->setDirectory(h->workingDirectory());
            }

            static void onSemanticPrompt(GhosttyTerminal, void* self, const GhosttyTerminalSemanticPrompt* ev) {
                auto* h = static_cast<VtHarness*>(self);
                if (ev->kind == GHOSTTY_SEMANTIC_PROMPT_PROMPT_START ||
                    ev->kind == GHOSTTY_SEMANTIC_PROMPT_COMMAND_END) {
                    ++h->promptCount;
                    if (h->gitModel) h->gitModel->onPromptReturned(h->workingDirectory());
                }
            }
        };

        GitPanelModel gitModel;
        VtHarness vt;
        vt.startDirectory = fakeHome;
        vt.gitModel = &gitModel;
        QCOMPARE(ghostty_terminal_new(nullptr, &vt.term, 120, 30), GHOSTTY_SUCCESS);
        ghostty_terminal_set(vt.term, GHOSTTY_TERMINAL_OPT_USERDATA, &vt);
        ghostty_terminal_set(vt.term, GHOSTTY_TERMINAL_OPT_PWD_CHANGED, (const void*)&VtHarness::onPwd);
        ghostty_terminal_set(vt.term, GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT, (const void*)&VtHarness::onSemanticPrompt);

        DaemonPty pty;
        pty.setServerPrepare(true);
        const auto cleanup = qScopeGuard([&] {
            if (vt.term) ghostty_terminal_free(vt.term);
            WorkspaceBackend::setCurrent(nullptr);
            backend.stop();
            pty.closeSession();
            control.detach();
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
            daemon.terminate();
            if (!daemon.waitForFinished(3000)) {
                daemon.kill();
                daemon.waitForFinished(2000);
            }
        });

        QByteArray rawOut;
        connect(&pty, &PtyBackend::output, this, [&](const QByteArray& chunk) {
            rawOut.append(chunk);
            ghostty_terminal_vt_write(vt.term, reinterpret_cast<const uint8_t*>(chunk.constData()),
                                      size_t(chunk.size()));
        });

        // Start default interactive shell via serverPrepare in fakeHome.
        QVERIFY2(pty.start(QString(), {}, fakeHome, {}, 120, 30, 0, 0), qPrintable(pty.lastError()));
        gitModel.setDirectory(vt.workingDirectory());
        gitModel.setPanelVisible(true);

        // Wait for initial shell prompt (OSC 7 + OSC 133;A).
        QTRY_VERIFY2_WITH_TIMEOUT(vt.promptCount >= 1 && vt.pwdCount >= 1,
                                  qPrintable(QStringLiteral("shell integration did not emit OSC 7/133; promptCount=%1 pwdCount=%2 out=%3")
                                                 .arg(vt.promptCount)
                                                 .arg(vt.pwdCount)
                                                 .arg(QString::fromUtf8(rawOut))),
                                  5000);

        // Step 1: Create ~/gittest with staged files a and b.
        pty.write("mkdir ~/gittest && cd ~/gittest && git init && touch a b && git add a b\n");

        const QString canonHome = QFileInfo(fakeHome).canonicalFilePath();
        const QString canonRepo1 = canonHome + QStringLiteral("/gittest");
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.repositoryRoot(), canonRepo1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.stagedCount(), 2, 5000);

        // Step 2: Run the exact user one-liner from inside ~/gittest.
        pty.write("mkdir ~/gittest2 && cd ~/gittest2 && git init\n");
        const QString canonRepo2 = canonHome + QStringLiteral("/gittest2");
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.repositoryRoot(), canonRepo2, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(gitModel.files().isEmpty() && gitModel.stagedCount() == 0, 5000);

        // Step 3: cd back to cached ~/gittest -> panel switches cleanly (in-flight
        // 133;D resolve for ~/gittest2 must not overwrite the cached hit).
        pty.write("cd ~/gittest\n");
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.repositoryRoot(), canonRepo1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(gitModel.stagedCount(), 2, 5000);

        // Step 4: cd into a non-repo folder -> panel clears to 'not a repository'.
        pty.write("mkdir ~/nonrepo && cd ~/nonrepo\n");
        QTRY_VERIFY_WITH_TIMEOUT(gitModel.repositoryRoot().isEmpty(), 5000);
        QVERIFY(gitModel.files().isEmpty());
        QCOMPARE(gitModel.stagedCount(), 0);
    }

    // Step 3d: fake `claude` on daemon PATH behind the remote shim receives
    // `--settings <claude-settings.json>`, fires status + telemetry + edit-gate
    // hooks over CORTLAND_SOCKET_PATH, routes approvals to the attached window,
    // preserves agent state across detach/reattach, and skips injection when
    // ~/.claude/settings.json already contains cortland-agent-status.
    void remoteClaudeFakeAgentLifecycleAndEditGate() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        const QString bashBin = QStandardPaths::findExecutable(QStringLiteral("bash"));
        QVERIFY2(!bashBin.isEmpty(), "bash not found on PATH");
        const QString pythonBin = QStandardPaths::findExecutable(QStringLiteral("python3"));
        QVERIFY2(!pythonBin.isEmpty(), "python3 not found on PATH");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3d-claude-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeBin = dir.filePath(QStringLiteral("fakebin"));
        const QString targetFile = dir.filePath(QStringLiteral("edit-target.txt"));
        const QString releaseFile = dir.filePath(QStringLiteral("release-claude"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeBin));
        {
            QFile tf(targetFile);
            QVERIFY(tf.open(QIODevice::WriteOnly));
            tf.write("hello old world\n");
        }

        // Write a fake `claude` script behind the shim that parses `--settings`,
        // runs SessionStart, UserPromptSubmit, PreToolUse (Edit -> edit-gate),
        // and Stop hooks in a new session (no /dev/tty, just like real Claude),
        // then waits for `releaseFile` so we can verify detach/reattach.
        const QString fakeClaudePath = fakeBin + QStringLiteral("/claude");
        {
            QFile fc(fakeClaudePath);
            QVERIFY(fc.open(QIODevice::WriteOnly));
            fc.write(
                "#!/usr/bin/env python3\n"
                "import json, os, subprocess, sys, time\n"
                "\n"
                "args = sys.argv[1:]\n"
                "if '--print-args' in args:\n"
                "    print('FAKE_CLAUDE_ARGS=' + '|'.join(args), flush=True)\n"
                "    sys.exit(0)\n"
                "\n"
                "settings_path = None\n"
                "for i, a in enumerate(args):\n"
                "    if a == '--settings' and i + 1 < len(args):\n"
                "        settings_path = args[i + 1]\n"
                "    elif a.startswith('--settings='):\n"
                "        settings_path = a.split('=', 1)[1]\n"
                "\n"
                "if not settings_path or not os.path.isfile(settings_path):\n"
                "    print('MISSING_SETTINGS', flush=True)\n"
                "    sys.exit(2)\n"
                "\n"
                "print('SETTINGS_PATH=' + settings_path, flush=True)\n"
                "with open(settings_path, 'r', encoding='utf-8') as f:\n"
                "    hooks = json.load(f).get('hooks', {})\n"
                "\n"
                "def run_event(event, payload, matcher=None):\n"
                "    outputs = []\n"
                "    for group in hooks.get(event, []):\n"
                "        gm = group.get('matcher')\n"
                "        if matcher is not None and gm != matcher:\n"
                "            continue\n"
                "        if matcher is None and gm:\n"
                "            continue\n"
                "        for h in group.get('hooks', []):\n"
                "            cmd = h.get('command', '')\n"
                "            proc = subprocess.run(\n"
                "                cmd, shell=True, input=json.dumps(payload), text=True,\n"
                "                capture_output=True, start_new_session=True, timeout=15\n"
                "            )\n"
                "            outputs.append((cmd, proc.returncode, proc.stdout.strip()))\n"
                "    return outputs\n"
                "\n"
                "run_event('SessionStart', {'hook_event_name': 'SessionStart'})\n"
                "run_event('UserPromptSubmit', {'hook_event_name': 'UserPromptSubmit'})\n"
                "print('EVENT_BUSY_SENT', flush=True)\n"
                "\n"
                "edit_payload = {\n"
                "    'hook_event_name': 'PreToolUse',\n"
                "    'tool_name': 'Edit',\n"
                "    'tool_input': {\n"
                "        'file_path': os.environ['TEST_EDIT_TARGET'],\n"
                "        'old_string': 'old',\n"
                "        'new_string': 'new',\n"
                "    },\n"
                "}\n"
                "gate_out = run_event('PreToolUse', edit_payload, matcher='Edit|Write')\n"
                "decision = ''\n"
                "for _, _, out in gate_out:\n"
                "    if out:\n"
                "        decision = out\n"
                "print('GATE_DECISION=' + decision, flush=True)\n"
                "\n"
                "run_event('Stop', {'hook_event_name': 'Stop'})\n"
                "print('EVENT_DONE_SENT', flush=True)\n"
                "\n"
                "release = os.environ['TEST_RELEASE_FILE']\n"
                "deadline = time.time() + 15.0\n"
                "while not os.path.exists(release) and time.time() < deadline:\n"
                "    time.sleep(0.05)\n"
                "print('FAKE_CLAUDE_EXIT', flush=True)\n");
            QVERIFY(fc.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup |
                                      QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther));
        }

        QProcess daemon;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), fakeHome);
        env.insert(QStringLiteral("SHELL"), bashBin);
        env.insert(QStringLiteral("PATH"), fakeBin + QLatin1Char(':') + env.value(QStringLiteral("PATH")));
        env.insert(QStringLiteral("TEST_EDIT_TARGET"), targetFile);
        env.insert(QStringLiteral("TEST_RELEASE_FILE"), releaseFile);
        daemon.setProcessEnvironment(env);
        daemon.start(daemonBin, {QStringLiteral("--socket"), remoteSock, QStringLiteral("--control-socket"), remoteCtrl,
                                 QStringLiteral("--idle-timeout"), QStringLiteral("30000"),
                                 QStringLiteral("--no-linger-check"), QStringLiteral("--remote-managed")});
        auto stopDaemon = qScopeGuard([&] {
            QFile rf(releaseFile);
            if (rf.open(QIODevice::WriteOnly)) rf.write("go\n");
            if (daemon.state() != QProcess::NotRunning) {
                daemon.terminate();
                if (!daemon.waitForFinished(3000)) {
                    daemon.kill();
                    daemon.waitForFinished(2000);
                }
            }
        });
        QVERIFY2(daemon.waitForStarted(5000), "failed to start cortlandd");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(remoteSock) && QFileInfo::exists(remoteCtrl), 5000);

        RemoteHostSpec spec;
        spec.name = QStringLiteral("claude-box");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(15000);
        QString startErr;
        QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
        auto stopTransport = qScopeGuard([&] {
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        });
        DaemonPty::setRemoteTransport(&transport);

        DaemonControlClient control;
        QVERIFY2(control.attach({}, {}, false, 3000), qPrintable(control.lastError()));

        QStringList seenStates;
        bool approvalResolved = false;
        QString approvalPath;
        connect(&control, &DaemonControlClient::stateEvent, this, [&](const QJsonObject& ev) {
            const QString kind = ev.value(QStringLiteral("kind")).toString();
            if (kind == QLatin1String("agent_state")) {
                seenStates << ev.value(QStringLiteral("agentState")).toObject().value(QStringLiteral("state")).toString();
            } else if (kind == QLatin1String("approvals")) {
                const QJsonArray pending = ev.value(QStringLiteral("approvals")).toArray();
                for (const QJsonValue& v : pending) {
                    const QJsonObject item = v.toObject();
                    if (!approvalResolved && item.value(QStringLiteral("path")).toString() == targetFile) {
                        approvalResolved = true;
                        approvalPath = item.value(QStringLiteral("path")).toString();
                        control.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_resolve")},
                                                  {QStringLiteral("id"), item.value(QStringLiteral("id")).toInt()},
                                                  {QStringLiteral("accepted"), true},
                                                  {QStringLiteral("remember"), QString()}});
                    }
                }
            }
        });

        DaemonPty pty;
        pty.setServerPrepare(true);
        QByteArray out;
        connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
        QVERIFY2(pty.start(QString(), {}, fakeHome, {}, 120, 30, 0, 0), qPrintable(pty.lastError()));
        const QString sessionId = pty.sessionId();
        QVERIFY(!sessionId.isEmpty());

        // Verify remote-managed PATH has CORTLAND_SHIM_DIR first and approval-mode
        // points under ~/.local/share/cortland/remote/shell/ (not ~/.config/cortland).
        pty.write("printf 'PATH=%s\\nMODE_FILE=%s\\nCTL=%s\\nENV_CHECK_DONE\\n' \"$PATH\" \"$CORTLAND_APPROVAL_MODE_FILE\" \"$(command -v cortland-ctl)\"\n");
        QTRY_VERIFY2_WITH_TIMEOUT(out.contains("ENV_CHECK_DONE"), qPrintable(QString::fromUtf8(out)), 5000);
        const QString envText = QString::fromUtf8(out);
        const QString expectedShimDir = fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/shims");
        const QString expectedModeFile = fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/approval-mode");
        QVERIFY2(envText.contains(QStringLiteral("PATH=") + expectedShimDir + QLatin1Char(':')), qPrintable(envText));
        QVERIFY2(envText.contains(QStringLiteral("MODE_FILE=") + expectedModeFile), qPrintable(envText));
        QVERIFY2(envText.contains(QStringLiteral("CTL=") + expectedShimDir + QStringLiteral("/cortland-ctl")),
                 qPrintable(envText));

        // Run `claude` in the interactive remote shell -> goes through shim -> injects --settings.
        pty.write("claude\n");
        QTRY_VERIFY2_WITH_TIMEOUT(out.contains("EVENT_DONE_SENT"), qPrintable(QString::fromUtf8(out)), 10000);
        QVERIFY2(approvalResolved, "edit-gate approval did not reach the remote window");
        QCOMPARE(approvalPath, targetFile);
        QVERIFY2(out.contains("\"permissionDecision\":\"allow\""), qPrintable(QString::fromUtf8(out)));
        QTRY_VERIFY2_WITH_TIMEOUT(seenStates.contains(QStringLiteral("working")) &&
                                      seenStates.contains(QStringLiteral("done")),
                                  qPrintable(seenStates.join(QLatin1Char(','))), 5000);

        // Detach window control channel and reattach -> agent state must survive.
        control.detach();
        DaemonControlClient control2;
        QVERIFY2(control2.attach({}, {}, false, 3000), qPrintable(control2.lastError()));
        const QJsonObject sessions = control2.snapshot().value(QStringLiteral("sessions")).toObject();
        const QJsonObject agentState = sessions.value(sessionId).toObject();
        QCOMPARE(agentState.value(QStringLiteral("state")).toString(), QStringLiteral("done"));
        QVERIFY(agentState.value(QStringLiteral("hookAuthoritative")).toBool());

        // Release fake claude so the shell returns to its prompt.
        {
            QFile rf(releaseFile);
            QVERIFY(rf.open(QIODevice::WriteOnly));
            rf.write("go\n");
        }
        QTRY_VERIFY2_WITH_TIMEOUT(out.contains("FAKE_CLAUDE_EXIT"), qPrintable(QString::fromUtf8(out)), 5000);

        // Duplicate-hook guard: when ~/.claude/settings.json already mentions
        // cortland-agent-status, the shim must NOT inject --settings.
        QVERIFY(QDir().mkpath(fakeHome + QStringLiteral("/.claude")));
        {
            QFile existing(fakeHome + QStringLiteral("/.claude/settings.json"));
            QVERIFY(existing.open(QIODevice::WriteOnly));
            existing.write("{\"hooks\":{\"Stop\":[{\"hooks\":[{\"type\":\"command\",\"command\":\"cortland-agent-status done\"}]}]}}\n");
        }
        out.clear();
        pty.write("claude --print-args\n");
        QTRY_VERIFY2_WITH_TIMEOUT(out.contains("FAKE_CLAUDE_ARGS="), qPrintable(QString::fromUtf8(out)), 5000);
        QVERIFY2(!out.contains("--settings"), qPrintable(QString::fromUtf8(out)));

        pty.closeSession();
        control2.detach();
    }

    // Step 3d: fake `codex` on daemon PATH behind the remote shim receives
    // `-c features.hooks=true` and `-c hooks.<Event>=[...]` overrides, fires
    // status hooks over CORTLAND_SOCKET_PATH, preserves state across
    // detach/reattach, and skips injection when ~/.codex/config.toml already
    // contains cortland-agent-status.
    void remoteCodexFakeAgentLifecycle() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        const QString bashBin = QStandardPaths::findExecutable(QStringLiteral("bash"));
        QVERIFY2(!bashBin.isEmpty(), "bash not found on PATH");
        const QString pythonBin = QStandardPaths::findExecutable(QStringLiteral("python3"));
        QVERIFY2(!pythonBin.isEmpty(), "python3 not found on PATH");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3d-codex-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeBin = dir.filePath(QStringLiteral("fakebin"));
        const QString releaseFile = dir.filePath(QStringLiteral("release-codex"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeBin));

        const QString fakeCodexPath = fakeBin + QStringLiteral("/codex");
        {
            QFile fc(fakeCodexPath);
            QVERIFY(fc.open(QIODevice::WriteOnly));
            fc.write(
                "#!/usr/bin/env python3\n"
                "import os, re, subprocess, sys, time\n"
                "\n"
                "args = sys.argv[1:]\n"
                "if '--print-args' in args:\n"
                "    print('FAKE_CODEX_ARGS=' + '|'.join(args), flush=True)\n"
                "    sys.exit(0)\n"
                "\n"
                "overrides = []\n"
                "i = 0\n"
                "while i < len(args):\n"
                "    if args[i] in ('-c', '--config') and i + 1 < len(args):\n"
                "        overrides.append(args[i + 1])\n"
                "        i += 2\n"
                "    else:\n"
                "        i += 1\n"
                "\n"
                "if 'features.hooks=true' not in overrides:\n"
                "    print('MISSING_FEATURES_HOOKS', flush=True)\n"
                "    sys.exit(2)\n"
                "\n"
                "event_cmds = {}\n"
                "for ov in overrides:\n"
                "    if ov.startswith('hooks.') and '=' in ov:\n"
                "        ev, val = ov.split('=', 1)\n"
                "        ev = ev[len('hooks.'):]\n"
                "        cmds = re.findall(r'command=\"((?:\\\\.|[^\"\\\\])*)\"', val)\n"
                "        event_cmds[ev] = [c.replace('\\\\\"', '\"').replace('\\\\\\\\', '\\\\') for c in cmds]\n"
                "\n"
                "for req_ev in ('UserPromptSubmit', 'PreToolUse', 'PermissionRequest', 'Stop'):\n"
                "    if req_ev not in event_cmds or not event_cmds[req_ev]:\n"
                "        print('MISSING_EVENT=' + req_ev, flush=True)\n"
                "        sys.exit(3)\n"
                "\n"
                "for cmd in event_cmds['UserPromptSubmit']:\n"
                "    subprocess.run(cmd, shell=True, input='{}', text=True, capture_output=True, start_new_session=True, timeout=15)\n"
                "print('CODEX_BUSY_SENT', flush=True)\n"
                "\n"
                "for cmd in event_cmds['Stop']:\n"
                "    subprocess.run(cmd, shell=True, input='{}', text=True, capture_output=True, start_new_session=True, timeout=15)\n"
                "print('CODEX_DONE_SENT', flush=True)\n"
                "\n"
                "release = os.environ['TEST_RELEASE_FILE']\n"
                "deadline = time.time() + 15.0\n"
                "while not os.path.exists(release) and time.time() < deadline:\n"
                "    time.sleep(0.05)\n"
                "print('FAKE_CODEX_EXIT', flush=True)\n");
            QVERIFY(fc.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup |
                                      QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther));
        }

        QProcess daemon;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), fakeHome);
        env.insert(QStringLiteral("SHELL"), bashBin);
        env.insert(QStringLiteral("PATH"), fakeBin + QLatin1Char(':') + env.value(QStringLiteral("PATH")));
        env.insert(QStringLiteral("TEST_RELEASE_FILE"), releaseFile);
        daemon.setProcessEnvironment(env);
        daemon.start(daemonBin, {QStringLiteral("--socket"), remoteSock, QStringLiteral("--control-socket"), remoteCtrl,
                                 QStringLiteral("--idle-timeout"), QStringLiteral("30000"),
                                 QStringLiteral("--no-linger-check"), QStringLiteral("--remote-managed")});
        auto stopDaemon = qScopeGuard([&] {
            QFile rf(releaseFile);
            if (rf.open(QIODevice::WriteOnly)) rf.write("go\n");
            if (daemon.state() != QProcess::NotRunning) {
                daemon.terminate();
                if (!daemon.waitForFinished(3000)) {
                    daemon.kill();
                    daemon.waitForFinished(2000);
                }
            }
        });
        QVERIFY2(daemon.waitForStarted(5000), "failed to start cortlandd");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(remoteSock) && QFileInfo::exists(remoteCtrl), 5000);

        RemoteHostSpec spec;
        spec.name = QStringLiteral("codex-box");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(15000);
        QString startErr;
        QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
        auto stopTransport = qScopeGuard([&] {
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        });
        DaemonPty::setRemoteTransport(&transport);

        DaemonControlClient control;
        QVERIFY2(control.attach({}, {}, false, 3000), qPrintable(control.lastError()));

        QStringList seenStates;
        connect(&control, &DaemonControlClient::stateEvent, this, [&](const QJsonObject& ev) {
            if (ev.value(QStringLiteral("kind")).toString() == QLatin1String("agent_state")) {
                seenStates << ev.value(QStringLiteral("agentState")).toObject().value(QStringLiteral("state")).toString();
            }
        });

        DaemonPty pty;
        pty.setServerPrepare(true);
        QByteArray out;
        connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
        QVERIFY2(pty.start(QString(), {}, fakeHome, {}, 120, 30, 0, 0), qPrintable(pty.lastError()));
        const QString sessionId = pty.sessionId();
        QVERIFY(!sessionId.isEmpty());

        pty.write("codex\n");
        QTRY_VERIFY2_WITH_TIMEOUT(out.contains("CODEX_DONE_SENT"), qPrintable(QString::fromUtf8(out)), 10000);
        QTRY_VERIFY2_WITH_TIMEOUT(seenStates.contains(QStringLiteral("working")) &&
                                      seenStates.contains(QStringLiteral("done")),
                                  qPrintable(seenStates.join(QLatin1Char(','))), 5000);

        // Detach and reattach -> state must survive.
        control.detach();
        DaemonControlClient control2;
        QVERIFY2(control2.attach({}, {}, false, 3000), qPrintable(control2.lastError()));
        const QJsonObject agentState =
            control2.snapshot().value(QStringLiteral("sessions")).toObject().value(sessionId).toObject();
        QCOMPARE(agentState.value(QStringLiteral("state")).toString(), QStringLiteral("done"));
        QVERIFY(agentState.value(QStringLiteral("hookAuthoritative")).toBool());

        {
            QFile rf(releaseFile);
            QVERIFY(rf.open(QIODevice::WriteOnly));
            rf.write("go\n");
        }
        QTRY_VERIFY2_WITH_TIMEOUT(out.contains("FAKE_CODEX_EXIT"), qPrintable(QString::fromUtf8(out)), 5000);

        // Duplicate-hook guard: when ~/.codex/config.toml already has
        // cortland-agent-status, the shim must NOT inject -c hooks.*.
        QVERIFY(QDir().mkpath(fakeHome + QStringLiteral("/.codex")));
        {
            QFile existing(fakeHome + QStringLiteral("/.codex/config.toml"));
            QVERIFY(existing.open(QIODevice::WriteOnly));
            existing.write("[features]\nhooks = true\n[[hooks.Stop]]\ncommand = \"cortland-agent-status done\"\n");
        }
        out.clear();
        pty.write("codex --print-args\n");
        QTRY_VERIFY2_WITH_TIMEOUT(out.contains("FAKE_CODEX_ARGS="), qPrintable(QString::fromUtf8(out)), 5000);
        QVERIFY2(!out.contains("hooks.UserPromptSubmit"), qPrintable(QString::fromUtf8(out)));

        pty.closeSession();
        control2.detach();
    }

    // Step 3d: bundle with all 4 helpers installs into remote/<ver>/ with 0755,
    // generated hook files point at ~/.local/share/cortland/remote/current/,
    // running every helper in fake HOME writes nothing outside
    // ~/.local/share/cortland/ and ~/.local/state/cortland/, and uninstall
    // removes it all cleanly.
    void remoteAgentsBoundaryHelpersAndUninstall() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        const QString toolsDir = QFileInfo(daemonBin).absolutePath();
        const QStringList helperNames = {QStringLiteral("cortland-agent-status"), QStringLiteral("cortland-ctl"),
                                         QStringLiteral("cortland-telemetry")};
        for (const QString& h : helperNames) {
            QVERIFY2(QFileInfo::exists(toolsDir + QLatin1Char('/') + h),
                     qPrintable(QStringLiteral("missing built helper: %1").arg(h)));
        }

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3d-boundary-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString bundleDir = dir.filePath(QStringLiteral("bundle"));
        const QString stageDir = dir.filePath(QStringLiteral("stage"));
        const QString auditLog = dir.filePath(QStringLiteral("remote-install.log"));
        QVERIFY(QDir().mkpath(fakeHome + QStringLiteral("/.local/share/otherapp")));
        QVERIFY(QDir().mkpath(fakeRuntime));
        QVERIFY(QDir().mkpath(bundleDir));
        QVERIFY(QDir().mkpath(stageDir));

        {
            QFile rc(fakeHome + QStringLiteral("/.bashrc"));
            QVERIFY(rc.open(QIODevice::WriteOnly));
            rc.write("# keep me\n");
            QFile other(fakeHome + QStringLiteral("/.local/share/otherapp/keep.txt"));
            QVERIFY(other.open(QIODevice::WriteOnly));
            other.write("untouched");
        }

        // Build a test tarball containing cortlandd + all 4 helpers.
        QVERIFY(QFile::copy(daemonBin, stageDir + QStringLiteral("/cortlandd")));
        for (const QString& h : helperNames) {
            QVERIFY(QFile::copy(toolsDir + QLatin1Char('/') + h, stageDir + QLatin1Char('/') + h));
        }
        const QString arch = hostUnameArch();
        const QString tarName = QStringLiteral("cortlandd-0.1.0-linux-%1.tar.gz").arg(arch);
        const QString tarPath = bundleDir + QLatin1Char('/') + tarName;
        QProcess tar;
        tar.start(QStringLiteral("tar"),
                  {QStringLiteral("-czf"), tarPath, QStringLiteral("-C"), stageDir, QStringLiteral("cortlandd"),
                   QStringLiteral("cortland-agent-status"), QStringLiteral("cortland-ctl"),
                   QStringLiteral("cortland-telemetry")});
        QVERIFY(tar.waitForFinished(10000) && tar.exitCode() == 0);

        QFile tf(tarPath);
        QVERIFY(tf.open(QIODevice::ReadOnly));
        const QByteArray tarBytes = tf.readAll();
        const QString sha = QString::fromLatin1(QCryptographicHash::hash(tarBytes, QCryptographicHash::Sha256).toHex());
        const QJsonObject manifest{
            {QStringLiteral("version"), QStringLiteral("0.1.0")},
            {QStringLiteral("buildId"), cortlandd::buildId()},
            {QStringLiteral("arches"),
             QJsonObject{{arch, QJsonObject{{QStringLiteral("file"), tarName},
                                            {QStringLiteral("sha256"), sha},
                                            {QStringLiteral("downloadBytes"), qint64(tarBytes.size())},
                                            {QStringLiteral("unpackedBytes"), qint64(tarBytes.size() * 2)},
                                            {QStringLiteral("glibcBaseline"), QStringLiteral("GLIBC_2.35")}}}}},
        };
        {
            QFile mf(bundleDir + QStringLiteral("/manifest.json"));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(QJsonDocument(manifest).toJson());
        }

        RemoteInstaller installer;
        installer.setSshExec(makeFakeSsh(fakeHome, fakeRuntime));
        installer.setBundleDirOverride(bundleDir);
        installer.setAuditLogPathOverride(auditLog);
        installer.setLocalBuildIdOverride(cortlandd::buildId());

        RemoteHostSpec spec;
        spec.name = QStringLiteral("boundbox");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("boundbox");

        const RemoteInstaller::ProbeResult pr = installer.probe(spec, QStringLiteral("0.1.0"), cortlandd::buildId());
        QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::NeedsInstall);
        const RemoteInstaller::ActionResult inst = installer.installOrUpdate(spec, pr.tarball, false, {});
        QVERIFY2(inst.ok, qPrintable(inst.error));

        const QString currentDir = fakeHome + QStringLiteral("/.local/share/cortland/remote/current");
        for (const QString& h : helperNames) {
            const QFileInfo fi(currentDir + QLatin1Char('/') + h);
            QVERIFY2(fi.exists() && fi.isExecutable(), qPrintable(fi.filePath()));
        }

        // Start managed daemon over bridge so shellintegration::install() runs.
        const QString bashBin = QStandardPaths::findExecutable(QStringLiteral("bash"));
        QVERIFY(!bashBin.isEmpty());
        RemoteHostSpec bridgeSpec;
        bridgeSpec.name = QStringLiteral("boundbox");
        bridgeSpec.transport = QStringLiteral("command");
        bridgeSpec.command = {QStringLiteral("/usr/bin/env"),
                              QStringLiteral("HOME=") + fakeHome,
                              QStringLiteral("SHELL=") + bashBin,
                              QStringLiteral("XDG_RUNTIME_DIR=") + fakeRuntime,
                              currentDir + QStringLiteral("/cortlandd"),
                              QStringLiteral("--bridge"),
                              QStringLiteral("--remote-managed"),
                              QStringLiteral("--no-linger-check")};
        RemoteTransport transport(bridgeSpec);
        QString startErr;
        QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
        DaemonPty::setRemoteTransport(&transport);

        {
            DaemonPty pty;
            pty.setServerPrepare(true);
            QByteArray out;
            connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
            QVERIFY2(pty.start(QString(), {}, fakeHome, {}, 80, 24, 0, 0), qPrintable(pty.lastError()));
            pty.write("echo READY_3D\n");
            QTRY_VERIFY_WITH_TIMEOUT(out.contains("READY_3D"), 5000);
            pty.closeSession();
        }

        // Verify generated agent hook files point at ~/.local/share/cortland/remote/current/.
        {
            QFile cs(fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/agents/claude-settings.json"));
            QVERIFY(cs.open(QIODevice::ReadOnly));
            const QByteArray data = cs.readAll();
            QVERIFY2(data.contains((currentDir + QStringLiteral("/cortland-agent-status")).toUtf8()),
                     qPrintable(QString::fromUtf8(data)));
            QVERIFY2(data.contains((currentDir + QStringLiteral("/cortland-telemetry")).toUtf8()),
                     qPrintable(QString::fromUtf8(data)));
        }
        {
            QFile cx(fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/agents/codex-hooks.sh"));
            QVERIFY(cx.open(QIODevice::ReadOnly));
            const QByteArray data = cx.readAll();
            QVERIFY2(data.contains((currentDir + QStringLiteral("/cortland-agent-status")).toUtf8()),
                     qPrintable(QString::fromUtf8(data)));
            QVERIFY2(data.contains((currentDir + QStringLiteral("/cortland-telemetry")).toUtf8()),
                     qPrintable(QString::fromUtf8(data)));
        }

        // Run each of the 4 helpers once inside fakeHome against the remote control socket.
        const QString ctrlSock = fakeRuntime + QStringLiteral("/cortland/cortland.sock");
        QProcessEnvironment helperEnv = QProcessEnvironment::systemEnvironment();
        helperEnv.insert(QStringLiteral("HOME"), fakeHome);
        helperEnv.insert(QStringLiteral("XDG_RUNTIME_DIR"), fakeRuntime);
        helperEnv.insert(QStringLiteral("CORTLAND_SOCKET_PATH"), ctrlSock);
        helperEnv.insert(QStringLiteral("CORTLAND_PANE_ID"), QStringLiteral("boundary-pane"));

        auto runHelper = [&](const QString& name, const QStringList& args, const QByteArray& stdinData = {}) {
            QProcess p;
            p.setProcessEnvironment(helperEnv);
            p.start(currentDir + QLatin1Char('/') + name, args);
            QVERIFY2(p.waitForStarted(5000), qPrintable(name));
            if (!stdinData.isEmpty()) p.write(stdinData);
            p.closeWriteChannel();
            QVERIFY2(p.waitForFinished(5000), qPrintable(name));
            QCOMPARE(p.exitCode(), 0);
        };
        runHelper(QStringLiteral("cortland-agent-status"), {QStringLiteral("busy")}, "{}");
        runHelper(QStringLiteral("cortland-telemetry"), {QStringLiteral("claude")}, "{}");
        runHelper(QStringLiteral("cortland-ctl"), {QStringLiteral("ping")});

        // Strict boundary check: NOTHING in fakeHome outside ~/.local/share/cortland/,
        // ~/.local/state/cortland/, and our seeded ~/.bashrc + ~/.local/share/otherapp/.
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.config")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.claude")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.codex")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.gemini")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.cache")));

        DaemonPty::setRemoteTransport(nullptr);
        transport.stop();

        // Uninstall removes all of ~/.local/share/cortland/remote/ cleanly.
        const auto uninst = installer.uninstall(spec, /*forceStopSessions=*/true);
        QVERIFY2(uninst.ok, qPrintable(uninst.error));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote")));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland")));
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/otherapp/keep.txt")));
        QFile rc(fakeHome + QStringLiteral("/.bashrc"));
        QVERIFY(rc.open(QIODevice::ReadOnly));
        QCOMPARE(rc.readAll(), QByteArray("# keep me\n"));
    }

    // Remote window syncs approval-mode (and approval-mode-sandbox) to the
    // remote-managed cortlandd on attach, change, and reconnect; edit-gate in a
    // remote pane honours the mode (review -> allow without pending approval;
    // ask -> pending approval).
    void remoteApprovalModeSyncAndEditGate() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        const QString helperDir = QFileInfo(daemonBin).absolutePath();
        const QString statusBin = helperDir + QStringLiteral("/cortland-agent-status");
        QVERIFY2(QFileInfo::exists(statusBin), qPrintable(statusBin));
        const QString bashBin = QStandardPaths::findExecutable(QStringLiteral("bash"));
        QVERIFY2(!bashBin.isEmpty(), "bash not found on PATH");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-3d-amode-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString remoteSock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString remoteCtrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString targetFile = dir.filePath(QStringLiteral("edit-target.txt"));
        QVERIFY(QDir().mkpath(fakeHome));
        {
            QFile tf(targetFile);
            QVERIFY(tf.open(QIODevice::WriteOnly));
            tf.write("hello old world\n");
        }

        const QString modeFile = fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/approval-mode");
        const QString sandboxModeFile =
            fakeHome + QStringLiteral("/.local/share/cortland/remote/shell/approval-mode-sandbox");
        auto readTrimmed = [](const QString& path) -> QByteArray {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) return {};
            return f.readAll().trimmed();
        };

        QProcess daemon;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), fakeHome);
        env.insert(QStringLiteral("SHELL"), bashBin);
        daemon.setProcessEnvironment(env);
        daemon.start(daemonBin, {QStringLiteral("--socket"), remoteSock, QStringLiteral("--control-socket"), remoteCtrl,
                                 QStringLiteral("--idle-timeout"), QStringLiteral("30000"),
                                 QStringLiteral("--no-linger-check"), QStringLiteral("--remote-managed")});
        auto stopDaemon = qScopeGuard([&] {
            if (daemon.state() != QProcess::NotRunning) {
                daemon.terminate();
                if (!daemon.waitForFinished(3000)) {
                    daemon.kill();
                    daemon.waitForFinished(2000);
                }
            }
        });
        QVERIFY2(daemon.waitForStarted(5000), "failed to start cortlandd");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(remoteSock) && QFileInfo::exists(remoteCtrl), 5000);

        RemoteHostSpec spec;
        spec.name = QStringLiteral("amode-box");
        spec.transport = QStringLiteral("command");
        spec.command = {daemonBin, QStringLiteral("--bridge"), QStringLiteral("--socket"), remoteSock,
                        QStringLiteral("--control-socket"), remoteCtrl, QStringLiteral("--no-linger-check")};

        RemoteTransport transport(spec);
        transport.setBackoffInitialMsForTest(100);
        QString startErr;
        QVERIFY2(transport.start(5000, &startErr), qPrintable(startErr));
        auto stopTransport = qScopeGuard([&] {
            DaemonPty::setRemoteTransport(nullptr);
            transport.stop();
        });
        DaemonPty::setRemoteTransport(&transport);

        // 1. Attach with mode = review -> remote files written, ~/.config untouched.
        DaemonControlClient control;
        control.setApprovalMode(QStringLiteral("review"), QStringLiteral("review"));
        QVERIFY2(control.attach({}, {}, false, 3000), qPrintable(control.lastError()));
        auto detachControl = qScopeGuard([&] { control.detach(); });

        QTRY_COMPARE_WITH_TIMEOUT(readTrimmed(modeFile), QByteArray("review"), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(readTrimmed(sandboxModeFile), QByteArray("review"), 3000);
        QVERIFY(!QFileInfo(modeFile).isSymLink());
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.config")));

        int pendingApprovalCount = 0;
        bool autoResolvePending = false;
        int resolvedCount = 0;
        connect(&control, &DaemonControlClient::stateEvent, this, [&](const QJsonObject& ev) {
            if (ev.value(QStringLiteral("kind")).toString() != QLatin1String("approvals")) return;
            const QJsonArray pending = ev.value(QStringLiteral("approvals")).toArray();
            if (!pending.isEmpty()) ++pendingApprovalCount;
            if (!autoResolvePending) return;
            for (const QJsonValue& v : pending) {
                const QJsonObject item = v.toObject();
                if (item.value(QStringLiteral("path")).toString() == targetFile) {
                    ++resolvedCount;
                    control.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_resolve")},
                                              {QStringLiteral("id"), item.value(QStringLiteral("id")).toInt()},
                                              {QStringLiteral("accepted"), true},
                                              {QStringLiteral("remember"), QString()}});
                }
            }
        });

        DaemonPty pty;
        pty.setServerPrepare(true);
        QByteArray out;
        connect(&pty, &PtyBackend::output, this, [&](const QByteArray& d) { out.append(d); });
        QVERIFY2(pty.start(QString(), {}, fakeHome, {}, 120, 30, 0, 0), qPrintable(pty.lastError()));
        auto closePty = qScopeGuard([&] { pty.closeSession(); });

        const QString editPayload =
            QStringLiteral("{\"hook_event_name\":\"PreToolUse\",\"tool_name\":\"Edit\","
                           "\"tool_input\":{\"file_path\":\"%1\",\"old_string\":\"old\",\"new_string\":\"new\"}}")
                .arg(targetFile);
        auto runEditGateInPane = [&](const QString& marker) {
            out.clear();
            const QString cmd = QStringLiteral("printf '%s' '%1' | '%2' edit-gate; printf '\\n%3\\n'\n")
                                    .arg(editPayload, statusBin, marker);
            pty.write(cmd.toUtf8());
            QTRY_VERIFY2_WITH_TIMEOUT(out.contains(marker.toUtf8()), qPrintable(QString::fromUtf8(out)), 8000);
        };

        // In review mode: edit-gate returns allow with NO pending approval.
        runEditGateInPane(QStringLiteral("GATE_REVIEW_DONE"));
        QVERIFY2(out.contains("\"permissionDecision\":\"allow\""), qPrintable(QString::fromUtf8(out)));
        QCOMPARE(pendingApprovalCount, 0);

        // 2. Change mode to ask in the window -> file updates -> invalid values ignored -> edit-gate parks approval.
        control.setApprovalMode(QStringLiteral("ask"), QStringLiteral("auto"));
        QTRY_COMPARE_WITH_TIMEOUT(readTrimmed(modeFile), QByteArray("ask"), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(readTrimmed(sandboxModeFile), QByteArray("auto"), 3000);

        // Invalid values must be rejected without corrupting the managed files.
        control.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_mode")},
                                  {QStringLiteral("mode"), QStringLiteral("../evil")},
                                  {QStringLiteral("sandboxMode"), QStringLiteral("bogus")}});
        QTest::qWait(100);
        QCOMPARE(readTrimmed(modeFile), QByteArray("ask"));
        QCOMPARE(readTrimmed(sandboxModeFile), QByteArray("auto"));

        autoResolvePending = true;
        runEditGateInPane(QStringLiteral("GATE_ASK_DONE"));
        QVERIFY2(out.contains("\"permissionDecision\":\"allow\""), qPrintable(QString::fromUtf8(out)));
        QVERIFY2(pendingApprovalCount >= 1, "edit-gate in ask mode did not create a pending approval");
        QVERIFY2(resolvedCount >= 1, "pending approval was not resolved");

        // 3. Reconnect re-sends the mode even if the remote file disappeared and mode changed while disconnected.
        QSignalSpy disconnectedSpy(&transport, &RemoteTransport::disconnected);
        QSignalSpy connectedSpy(&transport, &RemoteTransport::connected);
        QSignalSpy reattachedSpy(&control, &DaemonControlClient::reattached);

        const pid_t bridgePid = transport.transportPidForTest();
        QVERIFY(bridgePid > 0);
        ::kill(bridgePid, SIGKILL);
        QTRY_VERIFY_WITH_TIMEOUT(disconnectedSpy.count() >= 1, 3000);

        QFile::remove(modeFile);
        QFile::remove(sandboxModeFile);
        control.setApprovalMode(QStringLiteral("review"), QStringLiteral("bypass"));

        QTRY_VERIFY_WITH_TIMEOUT(connectedSpy.count() >= 1, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(reattachedSpy.count() >= 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(readTrimmed(modeFile), QByteArray("review"), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(readTrimmed(sandboxModeFile), QByteArray("bypass"), 3000);

        pendingApprovalCount = 0;
        autoResolvePending = false;
        runEditGateInPane(QStringLiteral("GATE_RECONNECT_DONE"));
        QVERIFY2(out.contains("\"permissionDecision\":\"allow\""), qPrintable(QString::fromUtf8(out)));
        QCOMPARE(pendingApprovalCount, 0);
    }

    // Local (non-remote-managed) cortlandd must ignore approval_mode updates
    // and never write approval-mode files or override local config.toml.
    void localDaemonIgnoresApprovalModeUpdate() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-local-amode-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        const QString fakeBase = dir.filePath(QStringLiteral("shellbase"));
        const QString targetFile = dir.filePath(QStringLiteral("target.txt"));
        QVERIFY(QDir().mkpath(fakeBase));
        {
            QFile cfg(cfgPath);
            QVERIFY(cfg.open(QIODevice::WriteOnly));
            cfg.write("[approval]\nmode = \"ask\"\n");
        }
        {
            QFile tf(targetFile);
            QVERIFY(tf.open(QIODevice::WriteOnly));
            tf.write("old\n");
        }

        shellintegration::setBaseDirectory(fakeBase);
        auto restoreBase = qScopeGuard([&] { shellintegration::setBaseDirectory(QString()); });

        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl, cfgPath);
        QVERIFY(daemon.listen());

        DaemonControlClient client;
        client.setApprovalMode(QStringLiteral("review"), QStringLiteral("review"));
        QVERIFY2(client.attach(sock, ctrl, false, 3000), qPrintable(client.lastError()));
        auto detachClient = qScopeGuard([&] { client.detach(); });

        client.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_mode")},
                                 {QStringLiteral("mode"), QStringLiteral("review")},
                                 {QStringLiteral("sandboxMode"), QStringLiteral("review")}});
        QTest::qWait(100);

        // Local daemon must NOT have written approval-mode files.
        QVERIFY(!QFileInfo::exists(fakeBase + QStringLiteral("/approval-mode")));
        QVERIFY(!QFileInfo::exists(fakeBase + QStringLiteral("/approval-mode-sandbox")));

        // Local daemon's ApprovalDesk must still follow config.toml ("ask") and park show_diff.
        bool parked = false;
        QMetaObject::invokeMethod(
            daemon.server,
            [&] {
                ApprovalDesk* desk = daemon.server->approvalDesk();
                QVERIFY(desk != nullptr);
                const int id = desk->request(QString(), targetFile, QStringLiteral("old\n"), QStringLiteral("new\n"),
                                             [](bool) {});
                parked = (id > 0);
                if (id > 0) desk->withdraw(id);
            },
            Qt::BlockingQueuedConnection);
        QVERIFY2(parked, "local daemon should still follow config.toml (ask) and park show_diff");
    }

    // --- Milestone 4, Step 4a: Device Takeover tests (cases 1-6) -------------

    // 1. Conflict metadata: Window A attaches; Window B attaches without
    //    takeover: true -> rejected with already_attached, supportsTakeover,
    //    and sanitized attachedWindow.label (never exposing windowToken).
    void takeoverConflictMetadata() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4a-1-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));

        DaemonControlClient winA;
        // Include control chars and >64 chars to also verify sanitization.
        const QString rawLabel = QStringLiteral("thinkpad\x07\n-a (local)");
        winA.setWindowLabel(rawLabel);
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        QVERIFY(winA.hasCapability(QStringLiteral("takeover")));
        QVERIFY(!winA.windowId().isEmpty());
        QVERIFY(!winA.windowToken().isEmpty());

        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        QVERIFY(!winB.attach(sock, ctrl, false, 3000, /*takeover=*/false));
        QVERIFY(winB.alreadyAttached());
        QVERIFY(winB.supportsTakeover());
        const QJsonObject attached = winB.attachedWindow();
        QCOMPARE(attached.value(QStringLiteral("label")).toString(), QStringLiteral("thinkpad-a (local)"));
        QCOMPARE(attached.value(QStringLiteral("remote")).toBool(true), false);
        QVERIFY(attached.value(QStringLiteral("attachedAtMs")).toInteger(0) > 0);
        QVERIFY(!attached.contains(QStringLiteral("windowToken")));
    }

    // 2. Clean takeover and displacement: Window B takes over -> Window A gets
    //    window_displaced before EOF, suppresses auto-reconnect, its pending
    //    forward fails without no_window, its PTYs detach, and Window B
    //    attaches to the live session with full replay while child stays alive.
    void takeoverCleanDisplacement() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4a-2-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });

        DaemonPty ptyA;
        ptyA.setWindowToken(winA.windowToken());
        QByteArray outA;
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo TAKEOVER_INIT_OK; cat")},
                            dir.path(), {}, 80, 24, 640, 384),
                 qPrintable(ptyA.lastError()));
        const QString sid = ptyA.sessionId();
        const pid_t childPid = ptyA.pid();
        QVERIFY(!sid.isEmpty());
        QVERIFY(processAlive(childPid));
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("TAKEOVER_INIT_OK"), 3000);

        // Hold an in-flight ForwardRequest on Window A without replying.
        int fwdReceived = 0;
        QObject::connect(&winA, &DaemonControlClient::forwardRequest, &winA, [&] { ++fwdReceived; });
        QFuture<QJsonObject> fwdFuture = QtConcurrent::run([ctrl]() -> QJsonObject {
            const QByteArray path = QFile::encodeName(ctrl);
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::memcpy(addr.sun_path, path.constData(), size_t(path.size()));
            const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) return {};
            if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                ::close(fd);
                return {};
            }
            const QByteArray line = "{\"action\":\"focus_attention\"}\n";
            (void)::send(fd, line.constData(), size_t(line.size()), MSG_NOSIGNAL);
            QByteArray resp;
            char buf[4096];
            while (!resp.contains('\n')) {
                pollfd p{fd, POLLIN, 0};
                if (::poll(&p, 1, 5000) <= 0) break;
                const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                resp.append(buf, n);
            }
            ::close(fd);
            return QJsonDocument::fromJson(resp.trimmed()).object();
        });
        QTRY_COMPARE_WITH_TIMEOUT(fwdReceived, 1, 3000);

        // Wire Window A displacement to pause its PTY (matching GUI wiring).
        QSignalSpy displacedSpy(&winA, &DaemonControlClient::displaced);
        QSignalSpy reattachedASpy(&winA, &DaemonControlClient::reattached);
        QObject::connect(&winA, &DaemonControlClient::displaced, &ptyA, [&] { ptyA.pauseForDisplacement(); });

        // Window B takes over.
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        QVERIFY2(winB.attach(sock, ctrl, false, 3000, /*takeover=*/true), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });
        QVERIFY(winB.displacedPrevious());
        QCOMPARE(winB.previousWindow().value(QStringLiteral("label")).toString(), QStringLiteral("laptop-a (local)"));
        QVERIFY(winB.windowToken() != winA.windowToken());

        // Window A must receive window_displaced before EOF and suppress reconnect.
        QTRY_COMPARE_WITH_TIMEOUT(displacedSpy.count(), 1, 3000);
        QVERIFY(winA.isDisplaced());
        QVERIFY(!winA.isAttached());
        QCOMPARE(winA.displacedByLabel(), QStringLiteral("desktop-b (local)"));
        QVERIFY(ptyA.isPaused());
        QVERIFY(!ptyA.reconnecting());

        // Pending forward must fail with takeover error and without no_window.
        fwdFuture.waitForFinished();
        const QJsonObject fwdResp = fwdFuture.result();
        QCOMPARE(fwdResp.value(QStringLiteral("ok")).toBool(true), false);
        QVERIFY(fwdResp.value(QStringLiteral("error")).toString().contains(QStringLiteral("displaced")));
        QVERIFY(!fwdResp.value(QStringLiteral("no_window")).toBool(false));

        // Keystrokes typed into paused ptyA must be dropped and A must not reconnect.
        ptyA.write("DROPPED_WHILE_PAUSED\n");
        QTest::qWait(250);
        QCOMPARE(reattachedASpy.count(), 0);
        QVERIFY(winA.isDisplaced());
        QVERIFY(processAlive(childPid));

        // Window B attaches to the live session and gets full replay.
        DaemonPty ptyB;
        ptyB.setWindowToken(winB.windowToken());
        QByteArray outB;
        QObject::connect(&ptyB, &PtyBackend::output, &ptyB, [&](const QByteArray& d) { outB.append(d); });
        QVERIFY2(ptyB.attach(sid, 80, 24, 640, 384), qPrintable(ptyB.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("TAKEOVER_INIT_OK"), 3000);
        QVERIFY(!outB.contains("DROPPED_WHILE_PAUSED"));

        // Safe close on displaced ptyA must NOT kill the session.
        ptyA.closeSession();
        QTest::qWait(100);
        QVERIFY(processAlive(childPid));
        ptyB.write("STILL_ALIVE_ON_B\n");
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("STILL_ALIVE_ON_B"), 3000);

        ptyB.closeSession();
    }

    // 3. Take back: Displaced Window A sends WindowAttach with takeover: true ->
    //    Window B receives window_displaced and pauses; Window A regains control
    //    and replays output emitted while paused.
    void takeoverTakeBack() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4a-3-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });

        DaemonPty ptyA;
        ptyA.setWindowToken(winA.windowToken());
        QByteArray outA;
        QSignalSpy replayResetA(&ptyA, &DaemonPty::reconnectedWithReplay);
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo START_A; cat")},
                            dir.path(), {}, 80, 24, 640, 384),
                 qPrintable(ptyA.lastError()));
        const QString sid = ptyA.sessionId();
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("START_A"), 3000);

        QObject::connect(&winA, &DaemonControlClient::displaced, &ptyA, [&] { ptyA.pauseForDisplacement(); });

        // Window B takes over.
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        QVERIFY2(winB.attach(sock, ctrl, false, 3000, /*takeover=*/true), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });
        QTRY_VERIFY_WITH_TIMEOUT(winA.isDisplaced() && ptyA.isPaused(), 3000);

        DaemonPty ptyB;
        ptyB.setWindowToken(winB.windowToken());
        QByteArray outB;
        QObject::connect(&ptyB, &PtyBackend::output, &ptyB, [&](const QByteArray& d) { outB.append(d); });
        QVERIFY2(ptyB.attach(sid, 80, 24, 640, 384), qPrintable(ptyB.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("START_A"), 3000);

        // Emit output while A is paused.
        ptyB.write("OUTPUT_WHILE_A_PAUSED\n");
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("OUTPUT_WHILE_A_PAUSED"), 3000);
        QVERIFY(!outA.contains("OUTPUT_WHILE_A_PAUSED"));

        QSignalSpy displacedBSpy(&winB, &DaemonControlClient::displaced);
        QObject::connect(&winB, &DaemonControlClient::displaced, &ptyB, [&] { ptyB.pauseForDisplacement(); });

        // Window A clicks "Take back here" (async startTakeover).
        QSignalSpy takeoverFinishedA(&winA, &DaemonControlClient::takeoverFinished);
        winA.startTakeover(3000);
        QTRY_COMPARE_WITH_TIMEOUT(takeoverFinishedA.count(), 1, 3000);
        QCOMPARE(takeoverFinishedA.first().at(0).toBool(), true);
        QCOMPARE(takeoverFinishedA.first().at(1).toString(), QStringLiteral("desktop-b (local)"));
        QCOMPARE(takeoverFinishedA.first().at(2).toBool(), true);
        QVERIFY(!winA.isDisplaced());
        QVERIFY(winA.isAttached());

        // Window B is now displaced and paused.
        QTRY_COMPARE_WITH_TIMEOUT(displacedBSpy.count(), 1, 3000);
        QVERIFY(winB.isDisplaced());
        QVERIFY(ptyB.isPaused());

        // Window A resumes its PTY and replays output produced while paused.
        outA.clear();
        ptyA.setWindowToken(winA.windowToken());
        ptyA.resumeFromDisplacement();
        QTRY_VERIFY_WITH_TIMEOUT(replayResetA.count() >= 1, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("OUTPUT_WHILE_A_PAUSED"), 3000);

        ptyA.closeSession();
    }

    // 4. Local single-instance vs. remote window: remote Window A attaches ->
    //    singleinstance::forwardNewTab sends local_only: true -> cortlandd
    //    replies no_window: true (NotRunning); when local Window L is attached,
    //    forwardNewTab forwards to L.
    void takeoverLocalOnlyNewTab() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4a-4-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));

        // Attach a remote window (raw v2 WindowAttach with remote: true).
        const QByteArray sockBytes = QFile::encodeName(sock);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, sockBytes.constData(), size_t(sockBytes.size()));
        const int rfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        QVERIFY(rfd >= 0);
        auto closeRfd = qScopeGuard([&] { ::close(rfd); });
        QCOMPARE(::connect(rfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

        const QByteArray hello = cortlandd::encodeHello(cortlandd::kProtocolVersion);
        QVERIFY(cortlandd::writeAllFd(rfd, hello.constData(), hello.size(), 2000));
        cortlandd::Frame f;
        QVERIFY(cortlandd::readFrameExactFd(rfd, f, 2000) && f.type == cortlandd::FrameType::HelloAck);

        const QByteArray attachRemote = cortlandd::encodeJsonFrame(cortlandd::FrameType::WindowAttach, {
            {QStringLiteral("remote"), true},
            {QStringLiteral("windowLabel"), QStringLiteral("laptop (remote)")},
        });
        QVERIFY(cortlandd::writeAllFd(rfd, attachRemote.constData(), attachRemote.size(), 2000));
        QVERIFY(cortlandd::readFrameExactFd(rfd, f, 2000) && f.type == cortlandd::FrameType::WindowAttachAck);
        QVERIFY(QJsonDocument::fromJson(f.payload).object().value(QStringLiteral("ok")).toBool(false));

        // singleinstance::forwardNewTab sends local_only: true -> must NOT route to remote window.
        const singleinstance::Result resRemoteOnly = singleinstance::forwardNewTab(ctrl, {}, {}, 1000);
        QCOMPARE(resRemoteOnly, singleinstance::Result::NotRunning);

        // Local Window L takes over and answers ForwardRequest for new_tab.
        DaemonControlClient localWin;
        localWin.setWindowLabel(QStringLiteral("workstation (local)"));
        QVERIFY2(localWin.attach(sock, ctrl, false, 3000, /*takeover=*/true), qPrintable(localWin.lastError()));
        auto detachLocal = qScopeGuard([&] { localWin.detach(); });

        int newTabForwards = 0;
        QObject::connect(&localWin, &DaemonControlClient::forwardRequest, &localWin,
                         [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                             if (req.value(QStringLiteral("action")).toString() == QLatin1String("new_tab")) {
                                 ++newTabForwards;
                                 localWin.sendForwardResponse(reqId, {{QStringLiteral("ok"), true}});
                             }
                         });

        // Run forwardNewTab off the test thread so localWin's QSocketNotifier can answer it.
        QFuture<singleinstance::Result> fwdFut = QtConcurrent::run([ctrl] {
            return singleinstance::forwardNewTab(ctrl, {}, {}, 2000);
        });
        QTRY_VERIFY_WITH_TIMEOUT(fwdFut.isFinished(), 3000);
        QCOMPARE(fwdFut.result(), singleinstance::Result::Forwarded);
        QCOMPARE(newTabForwards, 1);
    }

    // 5. Version skew (4a): old-style WindowAttach (no takeover/windowLabel)
    //    against new daemon; new window against simulated Step-3d daemon
    //    (setDisableTakeoverForTest(true)).
    void takeoverVersionSkew() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4a-5-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock1 = dir.filePath(QStringLiteral("d-new.sock"));
        const QString ctrl1 = dir.filePath(QStringLiteral("c-new.sock"));
        TestDaemon newDaemon(sock1, 30000, cortlandd::kDefaultExitedRetentionMs,
                             cortlandd::kMaxRetainedExitedSessions, ctrl1);
        QVERIFY2(newDaemon.listen(), qPrintable(newDaemon.lastError()));

        auto rawConnectAndAttach = [&](const QString& sockPath, const QJsonObject& req, QJsonObject& ackOut) -> int {
            const QByteArray b = QFile::encodeName(sockPath);
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::memcpy(addr.sun_path, b.constData(), size_t(b.size()));
            const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                if (fd >= 0) ::close(fd);
                return -1;
            }
            const QByteArray hello = cortlandd::encodeHello(cortlandd::kProtocolVersion);
            if (!cortlandd::writeAllFd(fd, hello.constData(), hello.size(), 2000)) {
                ::close(fd);
                return -1;
            }
            cortlandd::Frame f;
            if (!cortlandd::readFrameExactFd(fd, f, 2000) || f.type != cortlandd::FrameType::HelloAck) {
                ::close(fd);
                return -1;
            }
            const QByteArray attach = cortlandd::encodeJsonFrame(cortlandd::FrameType::WindowAttach, req);
            if (!cortlandd::writeAllFd(fd, attach.constData(), attach.size(), 2000) ||
                !cortlandd::readFrameExactFd(fd, f, 2000) || f.type != cortlandd::FrameType::WindowAttachAck) {
                ::close(fd);
                return -1;
            }
            ackOut = QJsonDocument::fromJson(f.payload).object();
            return fd;
        };

        // Part A: Old window (no windowLabel, no takeover) -> New daemon.
        QJsonObject oldAck1;
        const int oldFd1 = rawConnectAndAttach(sock1, {{QStringLiteral("sessionAutoApprove"), false}}, oldAck1);
        QVERIFY(oldFd1 >= 0);
        auto closeOld1 = qScopeGuard([&] { ::close(oldFd1); });
        QVERIFY(oldAck1.value(QStringLiteral("ok")).toBool(false));

        // Second old window gets already_attached: true in the exact expected shape.
        QJsonObject oldAck2;
        const int oldFd2 = rawConnectAndAttach(sock1, {{QStringLiteral("sessionAutoApprove"), false}}, oldAck2);
        QVERIFY(oldFd2 >= 0);
        auto closeOld2 = qScopeGuard([&] { ::close(oldFd2); });
        QCOMPARE(oldAck2.value(QStringLiteral("ok")).toBool(true), false);
        QCOMPARE(oldAck2.value(QStringLiteral("already_attached")).toBool(false), true);
        QCOMPARE(oldAck2.value(QStringLiteral("attachedWindow")).toObject().value(QStringLiteral("label")).toString(),
                 QStringLiteral("another window"));

        // New window takes over from old window; old window receives window_displaced before EOF.
        DaemonControlClient newWin;
        newWin.setWindowLabel(QStringLiteral("new-win (local)"));
        QVERIFY2(newWin.attach(sock1, ctrl1, false, 3000, /*takeover=*/true), qPrintable(newWin.lastError()));
        auto detachNew = qScopeGuard([&] { newWin.detach(); });
        cortlandd::Frame dispFrame;
        QVERIFY(cortlandd::readFrameExactFd(oldFd1, dispFrame, 2000));
        QCOMPARE(dispFrame.type, cortlandd::FrameType::StateEvent);
        QCOMPARE(QJsonDocument::fromJson(dispFrame.payload).object().value(QStringLiteral("kind")).toString(),
                 QStringLiteral("window_displaced"));

        // Part B: New window -> Simulated Step-3d daemon (disableTakeoverForTest).
        const QString sock2 = dir.filePath(QStringLiteral("d-old.sock"));
        const QString ctrl2 = dir.filePath(QStringLiteral("c-old.sock"));
        TestDaemon oldDaemon(sock2, 30000, cortlandd::kDefaultExitedRetentionMs,
                             cortlandd::kMaxRetainedExitedSessions, ctrl2);
        oldDaemon.setDisableTakeoverForTest(true);
        QVERIFY2(oldDaemon.listen(), qPrintable(oldDaemon.lastError()));

        DaemonControlClient winA;
        QVERIFY2(winA.attach(sock2, ctrl2, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        QVERIFY(!winA.hasCapability(QStringLiteral("takeover")));

        DaemonControlClient winB;
        QVERIFY(!winB.attach(sock2, ctrl2, false, 3000, /*takeover=*/false));
        QVERIFY(winB.alreadyAttached());
        QVERIFY(!winB.supportsTakeover());
        QVERIFY(winB.attachedWindow().isEmpty());

        // Even with takeover: true, simulated Step-3d daemon rejects and leaves winA attached.
        QVERIFY(!winB.attach(sock2, ctrl2, false, 3000, /*takeover=*/true));
        QVERIFY(winB.alreadyAttached());
        QVERIFY(!winB.supportsTakeover());
        QVERIFY(winA.isAttached());
    }

    // 6. Live upgrade with displaced window: Window A displaced by Window B ->
    //    --takeover upgrade -> Window B reconnects transparently while Window A
    //    stays paused and does not steal control.
    void takeoverLiveUpgradeWithDisplacedWindow() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4a-6-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        DaemonPty::setSocketPathOverride(sock);

        auto oldDaemon = std::make_unique<TestDaemon>(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                      cortlandd::kMaxRetainedExitedSessions, ctrl);
        oldDaemon->setBuildIdForTest(QStringLiteral("0.1.0-old-4a"));
        QVERIFY2(oldDaemon->listen(), qPrintable(oldDaemon->lastError()));

        // Window A attaches and starts a session.
        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });

        DaemonPty ptyA;
        ptyA.setWindowToken(winA.windowToken());
        QByteArray outA;
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo UPGRADE_LIVE; cat")},
                            dir.path(), {}, 80, 24, 640, 384),
                 qPrintable(ptyA.lastError()));
        const QString sid = ptyA.sessionId();
        const pid_t childPid = ptyA.pid();
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("UPGRADE_LIVE"), 3000);

        QSignalSpy reattachedASpy(&winA, &DaemonControlClient::reattached);
        QObject::connect(&winA, &DaemonControlClient::displaced, &ptyA, [&] { ptyA.pauseForDisplacement(); });

        // Window B displaces Window A and attaches to the session.
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        QVERIFY2(winB.attach(sock, ctrl, false, 3000, /*takeover=*/true), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });
        QTRY_VERIFY_WITH_TIMEOUT(winA.isDisplaced() && ptyA.isPaused(), 3000);

        DaemonPty ptyB;
        ptyB.setWindowToken(winB.windowToken());
        QByteArray outB;
        QObject::connect(&ptyB, &PtyBackend::output, &ptyB, [&](const QByteArray& d) { outB.append(d); });
        QVERIFY2(ptyB.attach(sid, 80, 24, 640, 384), qPrintable(ptyB.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("UPGRADE_LIVE"), 3000);

        QSignalSpy reattachedBSpy(&winB, &DaemonControlClient::reattached);

        // Live upgrade: new DaemonServer runs takeoverAndListen() against oldDaemon.
        auto newDaemon = std::make_unique<TestDaemon>(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                      cortlandd::kMaxRetainedExitedSessions, ctrl);
        newDaemon->setBuildIdForTest(QStringLiteral("0.1.0-new-4a"));
        bool handedOff = false;
        QMetaObject::invokeMethod(
            newDaemon->server,
            [&] { handedOff = newDaemon->server->takeoverAndListen(); },
            Qt::BlockingQueuedConnection);
        QVERIFY2(handedOff, qPrintable(newDaemon->lastError()));
        oldDaemon.reset();

        // Window B transparently reconnects; Window A stays paused and never steals control.
        QTRY_VERIFY_WITH_TIMEOUT(reattachedBSpy.count() >= 1, 5000);
        QVERIFY(winB.isAttached());
        QTest::qWait(300);
        QCOMPARE(reattachedASpy.count(), 0);
        QVERIFY(winA.isDisplaced());
        QVERIFY(!winA.isAttached());
        QVERIFY(ptyA.isPaused());
        QVERIFY(processAlive(childPid));

        // Window B's PTY still works after the upgrade.
        ptyB.write("POST_UPGRADE_B\n");
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("POST_UPGRADE_B"), 5000);

        ptyB.closeSession();
    }

    // 7. PTY reconnect race on takeover: even if ptyA is NOT paused before its
    //    socket EOF fires (racing ahead of window_displaced on the control
    //    socket), its reconnect Attach with the old windowToken is rejected
    //    with displaced:true, ptyA ends paused (not exited), ptyB on the same
    //    session keeps receiving output, and take-back later resumes ptyA.
    void takeoverPtyReconnectRaceRejected() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4a-race-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });

        DaemonPty ptyA;
        ptyA.setWindowToken(winA.windowToken());
        QByteArray outA;
        QSignalSpy finishedASpy(&ptyA, &PtyBackend::finished);
        QSignalSpy replayResetA(&ptyA, &DaemonPty::reconnectedWithReplay);
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo RACE_INIT; cat")},
                            dir.path(), {}, 80, 24, 640, 384),
                 qPrintable(ptyA.lastError()));
        const QString sid = ptyA.sessionId();
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("RACE_INIT"), 3000);

        // Intentionally do NOT connect winA::displaced -> ptyA.pauseForDisplacement()
        // so ptyA's EOF triggers attemptReconnect() with the old windowToken.
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        QVERIFY2(winB.attach(sock, ctrl, false, 3000, /*takeover=*/true), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });

        DaemonPty ptyB;
        ptyB.setWindowToken(winB.windowToken());
        QByteArray outB;
        QObject::connect(&ptyB, &PtyBackend::output, &ptyB, [&](const QByteArray& d) { outB.append(d); });
        QVERIFY2(ptyB.attach(sid, 80, 24, 640, 384), qPrintable(ptyB.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("RACE_INIT"), 3000);

        // ptyA must attempt reconnect, receive displaced:true, and pause (never exit).
        QTRY_VERIFY_WITH_TIMEOUT(ptyA.isPaused(), 3000);
        QCOMPARE(finishedASpy.count(), 0);
        QVERIFY(!ptyA.reconnecting());

        // ptyB must NOT have been stolen by ptyA's stale reconnect; live output still reaches ptyB.
        ptyB.write("PTYB_STILL_OWNED\n");
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("PTYB_STILL_OWNED"), 3000);
        QVERIFY(!outA.contains("PTYB_STILL_OWNED"));

        // Stale-token Spawn is also rejected with displaced:true and pauses cleanly.
        DaemonPty staleSpawn;
        staleSpawn.setWindowToken(winA.windowToken());
        QVERIFY(!staleSpawn.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo NOPE")},
                                  dir.path(), {}, 80, 24, 640, 384));
        QVERIFY(staleSpawn.isPaused());

        // Take back afterwards resumes ptyA and replays missed output.
        QObject::connect(&winB, &DaemonControlClient::displaced, &ptyB, [&] { ptyB.pauseForDisplacement(); });
        QSignalSpy takeoverA(&winA, &DaemonControlClient::takeoverFinished);
        winA.startTakeover(3000);
        QTRY_COMPARE_WITH_TIMEOUT(takeoverA.count(), 1, 3000);
        QCOMPARE(takeoverA.first().at(0).toBool(), true);

        outA.clear();
        ptyA.setWindowToken(winA.windowToken());
        ptyA.resumeFromDisplacement();
        QTRY_VERIFY_WITH_TIMEOUT(replayResetA.count() >= 1, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("PTYB_STILL_OWNED"), 3000);
        QCOMPARE(finishedASpy.count(), 0);

        ptyA.closeSession();
    }

    // --- Reopened split layouts: cortlandd keeps each tab's layout ---

    static QJsonArray listedTabLayouts(const QString& sock) {
        QJsonArray sessions, layouts;
        if (!DaemonPty::listSessions(sessions, sock, nullptr, &layouts)) return {};
        return layouts;
    }
    static QJsonObject tabLayoutById(const QJsonArray& layouts, const QString& tabId) {
        for (const QJsonValue& v : layouts)
            if (v.toObject().value(QStringLiteral("tabId")).toString() == tabId) return v.toObject();
        return {};
    }
    static QVariantMap splitTree(const QString& dir, const QVariantList& children, const QVariantList& sizes) {
        return {{QStringLiteral("split"), dir}, {QStringLiteral("children"), children}, {QStringLiteral("sizes"), sizes}};
    }
    static QVariantMap leafNode(const QString& id) { return {{QStringLiteral("pane"), id}}; }

    // A window's tab_layout updates are kept per tab, listed in SessionList,
    // pruned as sessions go, and a session belongs to one tab; the reopen
    // path groups sessions by them, and without them opens a tab each.
    void tabLayoutsStoredListedAndPruned() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-tablayout-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient win;
        QVERIFY2(win.attach(sock, ctrl, false, 3000), qPrintable(win.lastError()));
        auto detachWin = qScopeGuard([&] { win.detach(); });

        const QStringList paneIds{QStringLiteral("pane-a01"), QStringLiteral("pane-b02"), QStringLiteral("pane-c03"),
                                  QStringLiteral("pane-l04")};
        QStringList sids;
        for (const QString& paneId : paneIds) {
            DaemonPty pty;
            pty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), paneId}, {QStringLiteral("cwd"), dir.path()}});
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                               dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            sids << pty.sessionId();
        }
        auto killAll = qScopeGuard([&] { DaemonPty::killAllSessions(sock); });

        // No layout stored (SessionList as from an older daemon): every
        // session reopens in a tab of its own.
        QVERIFY(listedTabLayouts(sock).isEmpty());
        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        QVariantMap res = store.reconcileOrphanSessions({}, sock);
        QCOMPARE(res.value(QStringLiteral("sessions")).toList().size(), 4);
        QCOMPARE(res.value(QStringLiteral("tabs")).toList().size(), 4);
        for (const QVariant& t : res.value(QStringLiteral("tabs")).toList())
            QCOMPARE(t.toMap().value(QStringLiteral("panes")).toMap().size(), 1);

        // a | (b over c), c active; a session the daemon doesn't have is dropped.
        const QVariantMap tree = splitTree(
            QStringLiteral("row"),
            {leafNode(paneIds[0]), splitTree(QStringLiteral("column"), {leafNode(paneIds[1]), leafNode(paneIds[2])},
                                             {0.4, 0.6})},
            {0.3, 0.7});
        win.setTabLayout(QStringLiteral("tab-1"),
                         {{QStringLiteral("tree"), tree},
                          {QStringLiteral("activePane"), paneIds[2]},
                          {QStringLiteral("title"), QStringLiteral("work")},
                          {QStringLiteral("sessions"), QVariantMap{{paneIds[0], sids[0]},
                                                                   {paneIds[1], sids[1]},
                                                                   {paneIds[2], sids[2]},
                                                                   {QStringLiteral("ghost"), QStringLiteral("nope")}}}});
        QTRY_VERIFY_WITH_TIMEOUT(!tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-1")).isEmpty(), 3000);
        QJsonObject stored = tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-1"));
        QCOMPARE(stored.value(QStringLiteral("tree")).toObject().toVariantMap(), tree);
        QCOMPARE(stored.value(QStringLiteral("activePane")).toString(), paneIds[2]);
        QCOMPARE(stored.value(QStringLiteral("title")).toString(), QStringLiteral("work"));
        QCOMPARE(stored.value(QStringLiteral("sessions")).toObject(),
                 (QJsonObject{{paneIds[0], sids[0]}, {paneIds[1], sids[1]}, {paneIds[2], sids[2]}}));

        // Reopen (also as a window attached alongside, which lists attached
        // sessions): one split tab with the same tree, and the lone session.
        for (const bool includeAttached : {false, true}) {
            res = store.reconcileOrphanSessions({}, sock, includeAttached);
            const QVariantList tabs = res.value(QStringLiteral("tabs")).toList();
            QCOMPARE(tabs.size(), 2);
            const QVariantMap split = tabs[0].toMap();
            QCOMPARE(split.value(QStringLiteral("tree")).toMap(), tree);
            QCOMPARE(split.value(QStringLiteral("activePane")).toString(), paneIds[2]);
            QCOMPARE(split.value(QStringLiteral("title")).toString(), QStringLiteral("work"));
            QCOMPARE(split.value(QStringLiteral("panes")).toMap().value(paneIds[1]).toMap().value(QStringLiteral("sessionId")).toString(),
                     sids[1]);
            QCOMPARE(tabs[1].toMap().value(QStringLiteral("panes")).toMap().keys(), QStringList{paneIds[3]});
        }
        // A session restored from the session file is claimed: its pane drops out.
        res = store.reconcileOrphanSessions({sids[0]}, sock);
        QCOMPARE(res.value(QStringLiteral("tabs")).toList().first().toMap().value(QStringLiteral("tree")).toMap(),
                 splitTree(QStringLiteral("column"), {leafNode(paneIds[1]), leafNode(paneIds[2])}, {0.4, 0.6}));

        // Another tab (or window) lists c: c leaves tab-1.
        win.setTabLayout(QStringLiteral("tab-2"), {{QStringLiteral("tree"), leafNode(paneIds[2])},
                                                   {QStringLiteral("activePane"), paneIds[2]},
                                                   {QStringLiteral("sessions"), QVariantMap{{paneIds[2], sids[2]}}}});
        QTRY_VERIFY_WITH_TIMEOUT(!tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-2")).isEmpty(), 3000);
        stored = tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-1"));
        QCOMPARE(stored.value(QStringLiteral("sessions")).toObject(),
                 (QJsonObject{{paneIds[0], sids[0]}, {paneIds[1], sids[1]}}));

        // A closed session leaves its layout; one with none left is dropped.
        QVERIFY(DaemonPty::killSession(sids[1], sock));
        auto tab1Sessions = [&] {
            return tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-1")).value(QStringLiteral("sessions")).toObject();
        };
        QTRY_COMPARE_WITH_TIMEOUT(tab1Sessions().size(), 1, 3000);
        QVERIFY(DaemonPty::killSession(sids[2], sock));
        QTRY_VERIFY_WITH_TIMEOUT(tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-2")).isEmpty(), 3000);

        // A tab closed in the window is forgotten.
        win.forgetTabLayout(QStringLiteral("tab-1"));
        QTRY_VERIFY_WITH_TIMEOUT(listedTabLayouts(sock).isEmpty(), 3000);

        // Too many panes for one tab (over PaneLayout::kMaxPanes), or no tree: not stored.
        QVariantMap tooMany;
        for (int i = 0; i <= PaneLayout::kMaxPanes; ++i) tooMany.insert(QStringLiteral("p%1").arg(i), sids[i % 2 ? 3 : 0]);
        win.setTabLayout(QStringLiteral("tab-3"), {{QStringLiteral("tree"), leafNode(paneIds[0])},
                                                   {QStringLiteral("sessions"), tooMany}});
        win.setTabLayout(QStringLiteral("tab-4"), {{QStringLiteral("sessions"), QVariantMap{{paneIds[0], sids[0]}}}});
        // tab-5 is stored; once it is listed, the two before it were handled.
        win.setTabLayout(QStringLiteral("tab-5"), {{QStringLiteral("tree"), leafNode(paneIds[3])},
                                                   {QStringLiteral("sessions"), QVariantMap{{paneIds[3], sids[3]}}}});
        QTRY_VERIFY_WITH_TIMEOUT(!tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-5")).isEmpty(), 3000);
        QCOMPARE(listedTabLayouts(sock).size(), 1);
    }

    // The stored layouts survive a --takeover live upgrade (HandoffState),
    // and reopen as one split tab from the new daemon.
    void tabLayoutsSurviveTakeoverHandoff() {
        const QString bin = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortlandd"));
        if (!QFileInfo(bin).isExecutable()) QSKIP("cortlandd binary not built in build/tools/cortlandd");

        QTemporaryDir dir(QStringLiteral("/tmp/cd-tlho-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("c.sock"));
        qputenv("CORTLAND_DAEMON_BIN", bin.toUtf8());
        const auto cleanupEnv = qScopeGuard([&] {
            qunsetenv("CORTLAND_DAEMON_BUILD_ID");
            qunsetenv("CORTLAND_DAEMON_BIN");
            DaemonPty::killAllSessions(sock);
        });

        QProcess oldDaemon;
        QProcessEnvironment oldEnv = QProcessEnvironment::systemEnvironment();
        oldEnv.insert(QStringLiteral("CORTLAND_DAEMON_BUILD_ID"), QStringLiteral("tl-old"));
        oldEnv.remove(QStringLiteral("CORTLAND_SOCKET_PATH"));
        oldDaemon.setProcessEnvironment(oldEnv);
        oldDaemon.start(bin, {QStringLiteral("--socket"), sock, QStringLiteral("--control-socket"), ctrl,
                              QStringLiteral("--idle-timeout"), QStringLiteral("10000")});
        QVERIFY(oldDaemon.waitForStarted(3000));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(sock) && QFileInfo::exists(ctrl), 3000);

        qputenv("CORTLAND_DAEMON_BUILD_ID", "tl-old");
        DaemonPty::setSocketPathOverride(sock);
        const QStringList paneIds{QStringLiteral("pane-h01"), QStringLiteral("pane-h02"), QStringLiteral("pane-h03")};
        QStringList sids;
        for (const QString& paneId : paneIds) {
            DaemonPty pty;
            pty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), paneId}, {QStringLiteral("cwd"), dir.path()}});
            QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                               dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(pty.lastError()));
            sids << pty.sessionId();
        }
        const QVariantMap tree = splitTree(
            QStringLiteral("column"),
            {splitTree(QStringLiteral("row"), {leafNode(paneIds[0]), leafNode(paneIds[1])}, {0.65, 0.35}),
             leafNode(paneIds[2])},
            {0.55, 0.45});
        {
            DaemonControlClient win;
            QVERIFY2(win.attach(sock, ctrl, false, 3000), qPrintable(win.lastError()));
            win.setTabLayout(QStringLiteral("tab-h"),
                             {{QStringLiteral("tree"), tree},
                              {QStringLiteral("activePane"), paneIds[1]},
                              {QStringLiteral("title"), QStringLiteral("upgrade me")},
                              {QStringLiteral("sessions"), QVariantMap{{paneIds[0], sids[0]},
                                                                       {paneIds[1], sids[1]},
                                                                       {paneIds[2], sids[2]}}}});
            QTRY_VERIFY_WITH_TIMEOUT(!tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-h")).isEmpty(), 3000);
            win.detach();
        }
        const QJsonObject before = tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-h"));

        qputenv("CORTLAND_DAEMON_BUILD_ID", "tl-new");
        DaemonPty::setAutoStartEnabled(true);
        SessionStore store(dir.filePath(QStringLiteral("session.json")));
        QCOMPARE(store.checkDaemonOnStartup(sock).value(QStringLiteral("upgraded")).toBool(), true);
        QVERIFY2(oldDaemon.waitForFinished(5000), "old cortlandd did not exit after handoff");
        QCOMPARE(DaemonPty::probeDaemon(sock).buildId, QStringLiteral("tl-new"));

        const QJsonObject after = tabLayoutById(listedTabLayouts(sock), QStringLiteral("tab-h"));
        QCOMPARE(after, before);
        const QVariantList tabs = store.reconcileOrphanSessions({}, sock).value(QStringLiteral("tabs")).toList();
        QCOMPARE(tabs.size(), 1);
        QCOMPARE(tabs[0].toMap().value(QStringLiteral("tree")).toMap(), tree);
        QCOMPARE(tabs[0].toMap().value(QStringLiteral("activePane")).toString(), paneIds[1]);
        QCOMPARE(tabs[0].toMap().value(QStringLiteral("title")).toString(), QStringLiteral("upgrade me"));
    }

    // --- Milestone 4, Step 4b: Side-by-Side Multi-Attach tests (cases 7-14) ---

    // Runs a blocking control-socket call off the test thread (so window
    // clients on the test thread can answer forwards), pumping events.
    static QJsonObject callControlPumping(const QString& ctrlSock, const QJsonObject& req, int timeoutMs = 5000) {
        QFuture<QJsonObject> fut = QtConcurrent::run([ctrlSock, req, timeoutMs] {
            return sendIpcSync(ctrlSock, req, timeoutMs);
        });
        QElapsedTimer t;
        t.start();
        while (!fut.isFinished() && t.elapsed() < timeoutMs + 1000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        fut.waitForFinished();
        return fut.result();
    }

    // 7. Concurrent multi-attach and PTY fan-out: A and B both attach
    //    (B with multiAttach) to one live session -> output reaches both,
    //    input from either reaches the PTY, Exited reaches both. Without
    //    multiAttach a third window is still rejected exactly as in 4a.
    void multiAttachPtyFanOut() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-7-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        QVERIFY(winA.hasCapability(QStringLiteral("multi_window")));

        // Without multiAttach a second window is rejected as in 4a, and is
        // told side-by-side attach is possible.
        DaemonControlClient winC;
        QVERIFY(!winC.attach(sock, ctrl, false, 3000));
        QVERIFY(winC.alreadyAttached());
        QVERIFY(winC.supportsTakeover());
        QVERIFY(winC.supportsMultiAttach());

        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        winB.setMultiAttach(true);
        QSignalSpy eventsA(&winA, &DaemonControlClient::stateEvent);
        QVERIFY2(winB.attach(sock, ctrl, false, 3000), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });
        QVERIFY(winB.attachedAlongside());
        QVERIFY(!winB.displacedPrevious());
        QVERIFY(winB.windowToken() != winA.windowToken());
        QVERIFY(!winA.isDisplaced());
        QCOMPARE(winB.snapshot().value(QStringLiteral("windows")).toArray().size(), 2);
        // A hears that B joined.
        QTRY_VERIFY_WITH_TIMEOUT(std::any_of(eventsA.cbegin(), eventsA.cend(), [](const QList<QVariant>& a) {
                                     const QJsonObject ev = a.first().toJsonObject();
                                     return ev.value(QStringLiteral("kind")).toString() == QLatin1String("window_list") &&
                                            ev.value(QStringLiteral("windows")).toArray().size() == 2;
                                 }),
                                 3000);

        DaemonPty ptyA;
        ptyA.setWindowToken(winA.windowToken());
        QByteArray outA;
        QSignalSpy finishedA(&ptyA, &PtyBackend::finished);
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo FANOUT_INIT; cat")},
                            dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(ptyA.lastError()));
        const QString sid = ptyA.sessionId();
        const pid_t childPid = ptyA.pid();
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("FANOUT_INIT"), 3000);

        DaemonPty ptyB;
        ptyB.setWindowToken(winB.windowToken());
        QByteArray outB;
        QSignalSpy finishedB(&ptyB, &PtyBackend::finished);
        QObject::connect(&ptyB, &PtyBackend::output, &ptyB, [&](const QByteArray& d) { outB.append(d); });
        QVERIFY2(ptyB.attach(sid, 80, 24, 0, 0), qPrintable(ptyB.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("FANOUT_INIT"), 3000);

        // Both stay attached: SessionList reports attachedCount 2.
        QJsonArray listed;
        QVERIFY(DaemonPty::listSessions(listed, sock));
        QCOMPARE(listed.size(), 1);
        QCOMPARE(listed.first().toObject().value(QStringLiteral("attached")).toBool(), true);
        QCOMPARE(listed.first().toObject().value(QStringLiteral("attachedCount")).toInt(), 2);

        ptyB.write("TYPED_IN_B\n");
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("TYPED_IN_B") && outB.contains("TYPED_IN_B"), 3000);
        ptyA.write("TYPED_IN_A\n");
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("TYPED_IN_A") && outB.contains("TYPED_IN_A"), 3000);
        QVERIFY(processAlive(childPid));

        // End of input: cat and the shell exit; Exited reaches both windows.
        ptyA.write("\x04");
        QTRY_VERIFY_WITH_TIMEOUT(finishedA.count() == 1 && finishedB.count() == 1, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(daemon.sessionCount(), 0, 3000);
    }

    // 8. Approval fan-out and first-to-answer wins: a parked show_diff shows
    //    in A and B -> A resolves -> B's resolve is a no-op -> both get empty
    //    approvals and one diff event carrying resolvedBy.
    void multiAttachApprovalFirstAnswerWins() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-8-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[approval]\nmode = \"ask\"\n");
        }
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl, cfgPath);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        winB.setMultiAttach(true);
        QVERIFY2(winB.attach(sock, ctrl, false, 3000), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });

        const QString paneId = QStringLiteral("44444444-5555-4666-8777-888888888888");
        DaemonPty pty;
        pty.setWindowToken(winA.windowToken());
        pty.setSpawnMetadata({{QStringLiteral("paneId"), paneId}});
        QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                           dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(pty.lastError()));
        auto closePty = qScopeGuard([&] { pty.closeSession(); });

        QList<QJsonObject> evA, evB;
        QObject::connect(&winA, &DaemonControlClient::stateEvent, &winA, [&](const QJsonObject& e) { evA << e; });
        QObject::connect(&winB, &DaemonControlClient::stateEvent, &winB, [&](const QJsonObject& e) { evB << e; });
        auto lastApprovals = [](const QList<QJsonObject>& evs) -> QJsonArray {
            for (auto it = evs.crbegin(); it != evs.crend(); ++it) {
                if (it->value(QStringLiteral("kind")).toString() == QLatin1String("approvals"))
                    return it->value(QStringLiteral("approvals")).toArray();
            }
            return {};
        };
        auto diffEvents = [](const QList<QJsonObject>& evs) {
            QList<QJsonObject> out;
            for (const QJsonObject& e : evs)
                if (e.value(QStringLiteral("kind")).toString() == QLatin1String("diff") &&
                    e.value(QStringLiteral("decision")).toString() != QLatin1String("pending"))
                    out << e;
            return out;
        };

        // Park a show_diff on its own connection (answered once resolved).
        auto parkDiff = [&](const QString& name) {
            return QtConcurrent::run([ctrl, paneId, path = dir.filePath(name)] {
                return sendIpcSync(ctrl, {{QStringLiteral("action"), QStringLiteral("show_diff")},
                                          {QStringLiteral("pane_id"), paneId},
                                          {QStringLiteral("path"), path},
                                          {QStringLiteral("old"), QStringLiteral("old\n")},
                                          {QStringLiteral("new"), QStringLiteral("new\n")}},
                                   8000);
            });
        };

        // Round 1: both windows answer at once; exactly one wins.
        QFuture<QJsonObject> diff1 = parkDiff(QStringLiteral("one.txt"));
        QTRY_VERIFY_WITH_TIMEOUT(lastApprovals(evA).size() == 1 && lastApprovals(evB).size() == 1, 3000);
        const int id1 = lastApprovals(evA).first().toObject().value(QStringLiteral("id")).toInt();
        QCOMPARE(lastApprovals(evB).first().toObject().value(QStringLiteral("id")).toInt(), id1);
        winA.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_resolve")},
                               {QStringLiteral("id"), id1},
                               {QStringLiteral("accepted"), true},
                               {QStringLiteral("remember"), QString()}});
        winB.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_resolve")},
                               {QStringLiteral("id"), id1},
                               {QStringLiteral("accepted"), false},
                               {QStringLiteral("remember"), QString()}});
        QTRY_VERIFY_WITH_TIMEOUT(diff1.isFinished(), 5000);
        const QJsonObject reply1 = diff1.result();
        QVERIFY(reply1.value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(diffEvents(evA).size() == 1 && diffEvents(evB).size() == 1, 3000);
        QTest::qWait(150);
        QCOMPARE(diffEvents(evA).size(), 1); // the loser's resolve changed nothing
        QCOMPARE(diffEvents(evB).size(), 1);
        const QString winner = diffEvents(evA).first().value(QStringLiteral("resolvedBy")).toString();
        QCOMPARE(diffEvents(evB).first().value(QStringLiteral("resolvedBy")).toString(), winner);
        QVERIFY(winner == QLatin1String("laptop-a (local)") || winner == QLatin1String("desktop-b (local)"));
        QCOMPARE(reply1.value(QStringLiteral("accepted")).toBool(), winner == QLatin1String("laptop-a (local)"));
        QTRY_VERIFY_WITH_TIMEOUT(lastApprovals(evA).isEmpty() && lastApprovals(evB).isEmpty(), 3000);

        // Round 2: A answers first; B's later answer for the same id is a no-op.
        evA.clear();
        evB.clear();
        QFuture<QJsonObject> diff2 = parkDiff(QStringLiteral("two.txt"));
        QTRY_VERIFY_WITH_TIMEOUT(lastApprovals(evA).size() == 1 && lastApprovals(evB).size() == 1, 3000);
        const int id2 = lastApprovals(evB).first().toObject().value(QStringLiteral("id")).toInt();
        winA.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_resolve")},
                               {QStringLiteral("id"), id2},
                               {QStringLiteral("accepted"), true},
                               {QStringLiteral("remember"), QString()}});
        QTRY_VERIFY_WITH_TIMEOUT(diffEvents(evB).size() == 1, 3000);
        QCOMPARE(diffEvents(evB).first().value(QStringLiteral("resolvedBy")).toString(),
                 QStringLiteral("laptop-a (local)"));
        QCOMPARE(diffEvents(evB).first().value(QStringLiteral("decision")).toString(), QStringLiteral("accepted"));
        QTRY_VERIFY_WITH_TIMEOUT(lastApprovals(evB).isEmpty(), 3000);
        winB.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_resolve")},
                               {QStringLiteral("id"), id2},
                               {QStringLiteral("accepted"), false},
                               {QStringLiteral("remember"), QString()}});
        QTRY_VERIFY_WITH_TIMEOUT(diff2.isFinished(), 5000);
        QCOMPARE(diff2.result().value(QStringLiteral("accepted")).toBool(), true);
        QTest::qWait(150);
        QCOMPARE(diffEvents(evA).size(), 1);
        QCOMPARE(diffEvents(evB).size(), 1);
    }

    // 9. Agent state and task fan-out: an agent_status hook and task_new /
    //    task note events reach A and B; a session spawned from A emits
    //    session_opened to B only.
    void multiAttachStateAndTaskFanOut() {
        const QString ctlBin =
            QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../tools/cortland-ctl"));
        QVERIFY2(QFileInfo(ctlBin).isExecutable(), "cortland-ctl not built in build/tools (run bin/build)");
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-9-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        winB.setMultiAttach(true);
        QVERIFY2(winB.attach(sock, ctrl, false, 3000), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });

        QList<QJsonObject> evA, evB;
        QObject::connect(&winA, &DaemonControlClient::stateEvent, &winA, [&](const QJsonObject& e) { evA << e; });
        QObject::connect(&winB, &DaemonControlClient::stateEvent, &winB, [&](const QJsonObject& e) { evB << e; });
        auto find = [](const QList<QJsonObject>& evs, const QString& kind,
                       std::function<bool(const QJsonObject&)> pred = {}) -> QJsonObject {
            for (const QJsonObject& e : evs)
                if (e.value(QStringLiteral("kind")).toString() == kind && (!pred || pred(e))) return e;
            return {};
        };

        const QString paneId = QStringLiteral("55555555-6666-4777-8888-999999999999");
        DaemonPty ptyA;
        ptyA.setWindowToken(winA.windowToken());
        ptyA.setSpawnMetadata({{QStringLiteral("paneId"), paneId}, {QStringLiteral("title"), QStringLiteral("lead")}});
        QByteArray outA;
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"), {}, dir.path(),
                            {QStringLiteral("CORTLAND_SOCKET_PATH=") + ctrl, QStringLiteral("PS1=$ ")}, 80, 24, 0, 0),
                 qPrintable(ptyA.lastError()));
        auto closePty = qScopeGuard([&] { ptyA.closeSession(); });
        const QString sid = ptyA.sessionId();

        // session_opened reaches B (with the pane id), never the spawner A.
        QTRY_VERIFY_WITH_TIMEOUT(!find(evB, QStringLiteral("session_opened")).isEmpty(), 3000);
        const QJsonObject opened = find(evB, QStringLiteral("session_opened"));
        QCOMPARE(opened.value(QStringLiteral("sessionId")).toString(), sid);
        QCOMPARE(opened.value(QStringLiteral("paneId")).toString(), paneId);
        QCOMPARE(opened.value(QStringLiteral("meta")).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("lead"));
        QVERIFY(find(evA, QStringLiteral("session_opened")).isEmpty());

        // An agent_status hook fans out to both windows.
        const QJsonObject rep = sendIpcSync(ctrl, {{QStringLiteral("action"), QStringLiteral("agent_status")},
                                                   {QStringLiteral("pane_id"), paneId},
                                                   {QStringLiteral("status"), QStringLiteral("busy")},
                                                   {QStringLiteral("protocol_version"), 2}});
        QVERIFY(rep.value(QStringLiteral("ok")).toBool());
        auto isBusy = [&](const QJsonObject& e) {
            return e.value(QStringLiteral("paneId")).toString() == paneId &&
                   e.value(QStringLiteral("agentState")).toObject().value(QStringLiteral("state")).toString() ==
                       QLatin1String("working");
        };
        QTRY_VERIFY_WITH_TIMEOUT(!find(evA, QStringLiteral("agent_state"), isBusy).isEmpty() &&
                                     !find(evB, QStringLiteral("agent_state"), isBusy).isEmpty(),
                                 3000);

        // task new, run inside the pane (it becomes the lead), reaches both.
        ptyA.write(QStringLiteral("'%1' task new 'fan-out check'; echo TASK_NEW_DONE\n").arg(ctlBin).toUtf8());
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("TASK_NEW_DONE"), 5000);
        auto hasTask = [](const QJsonObject& e) { return e.value(QStringLiteral("task")).isObject(); };
        QTRY_VERIFY_WITH_TIMEOUT(!find(evA, QStringLiteral("tasks"), hasTask).isEmpty() &&
                                     !find(evB, QStringLiteral("tasks"), hasTask).isEmpty(),
                                 3000);
        const QJsonObject taskObj =
            find(evB, QStringLiteral("tasks"), hasTask).value(QStringLiteral("task")).toObject();
        const QString taskId = taskObj.value(QStringLiteral("id")).toString();
        QVERIFY(!taskId.isEmpty());

        // A task log entry (note) also fans out to both.
        evA.clear();
        evB.clear();
        const QJsonObject note = sendIpcSync(ctrl, {{QStringLiteral("action"), QStringLiteral("task_note")},
                                                    {QStringLiteral("task"), taskId},
                                                    {QStringLiteral("text"), QStringLiteral("progress from a worker")}});
        QVERIFY2(note.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(note).toJson()));
        QTRY_VERIFY_WITH_TIMEOUT(!find(evA, QStringLiteral("tasks"), hasTask).isEmpty() &&
                                     !find(evB, QStringLiteral("tasks"), hasTask).isEmpty(),
                                 3000);
    }

    // 10. Size ownership and SIGWINCH: A (120x40) and B (80x24) on one
    //     session -> A types (120x40); B resizes to 70x20 without focus or
    //     input (stays 120x40); B types (70x20, child gets SIGWINCH); A
    //     focuses (120x40 again); B owns again then disconnects (back to A).
    void multiAttachSizeOwnership() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-10-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("desktop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("laptop-b (local)"));
        winB.setMultiAttach(true);
        QVERIFY2(winB.attach(sock, ctrl, false, 3000), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });
        QList<QJsonObject> evA;
        QObject::connect(&winA, &DaemonControlClient::stateEvent, &winA, [&](const QJsonObject& e) { evA << e; });

        const QString paneId = QStringLiteral("66666666-7777-4888-8999-aaaaaaaaaaaa");
        DaemonPty ptyA;
        ptyA.setWindowToken(winA.windowToken());
        ptyA.setSpawnMetadata({{QStringLiteral("paneId"), paneId}});
        QByteArray outA;
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        // Every SIGWINCH prints the tty size the child sees.
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"),
                            {QStringLiteral("-c"),
                             QStringLiteral("stty -echo; trap 'echo WINCH $(stty size)' WINCH; echo SIZE_READY; "
                                            "while :; do sleep 0.05; done")},
                            dir.path(), {}, 120, 40, 0, 0),
                 qPrintable(ptyA.lastError()));
        auto closePty = qScopeGuard([&] { ptyA.closeSession(); });
        const QString sid = ptyA.sessionId();
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("SIZE_READY"), 3000);
        QCOMPARE(daemon.sizeOwner(sid), winA.windowToken());

        auto ptyB = std::make_unique<DaemonPty>();
        ptyB->setWindowToken(winB.windowToken());
        QVERIFY2(ptyB->attach(sid, 80, 24, 0, 0), qPrintable(ptyB->lastError()));
        // A joining viewer does not take the size.
        QCOMPARE(daemon.ptySize(sid), qMakePair(120, 40));
        QCOMPARE(daemon.sizeOwner(sid), winA.windowToken());

        ptyA.write("a");
        QTest::qWait(100);
        QCOMPARE(daemon.ptySize(sid), qMakePair(120, 40));

        // Non-owner resize: stored, PTY untouched, no SIGWINCH.
        outA.clear();
        ptyB->resize(70, 20, 0, 0);
        QTest::qWait(300);
        QCOMPARE(daemon.ptySize(sid), qMakePair(120, 40));
        QVERIFY2(!outA.contains("WINCH"), outA.constData());

        // B types: B owns the size, the PTY resizes, the child sees SIGWINCH.
        evA.clear();
        ptyB->write("b");
        QTRY_COMPARE_WITH_TIMEOUT(daemon.ptySize(sid), qMakePair(70, 20), 3000);
        QCOMPARE(daemon.sizeOwner(sid), winB.windowToken());
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("WINCH 20 70"), 3000);
        auto sizeEvent = [&](int cols, int rows) {
            for (const QJsonObject& e : evA) {
                if (e.value(QStringLiteral("kind")).toString() == QLatin1String("session_size") &&
                    e.value(QStringLiteral("sessionId")).toString() == sid &&
                    e.value(QStringLiteral("cols")).toInt() == cols && e.value(QStringLiteral("rows")).toInt() == rows)
                    return e;
            }
            return QJsonObject{};
        };
        QTRY_VERIFY_WITH_TIMEOUT(!sizeEvent(70, 20).isEmpty(), 3000);
        QCOMPARE(sizeEvent(70, 20).value(QStringLiteral("ownerLabel")).toString(), QStringLiteral("laptop-b (local)"));

        // A focuses the pane: A owns again (120x40, SIGWINCH).
        outA.clear();
        winA.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("focus")}, {QStringLiteral("paneId"), paneId}});
        QTRY_COMPARE_WITH_TIMEOUT(daemon.ptySize(sid), qMakePair(120, 40), 3000);
        QCOMPARE(daemon.sizeOwner(sid), winA.windowToken());
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("WINCH 40 120"), 3000);

        // B takes it back by typing, then disconnects: ownership falls back to A.
        ptyB->write("b");
        QTRY_COMPARE_WITH_TIMEOUT(daemon.ptySize(sid), qMakePair(70, 20), 3000);
        outA.clear();
        ptyB.reset(); // detaches without killing
        QTRY_COMPARE_WITH_TIMEOUT(daemon.ptySize(sid), qMakePair(120, 40), 3000);
        QCOMPARE(daemon.sizeOwner(sid), winA.windowToken());
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("WINCH 40 120"), 3000);
    }

    // 11. Approval mode ownership on a --remote-managed daemon: A sets
    //     review, B attaches with its local default ask -> daemon stays
    //     review and says so in B's snapshot; B explicitly picks ask ->
    //     daemon switches and A is told who changed it.
    void multiAttachApprovalModeOwnership() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-11-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        const QString shellBase = dir.filePath(QStringLiteral("shellbase"));
        QVERIFY(QDir().mkpath(shellBase));
        shellintegration::setBaseDirectory(shellBase);
        auto restoreBase = qScopeGuard([&] { shellintegration::setBaseDirectory(QString()); });
        auto readMode = [&](const QString& name) {
            QFile f(QDir(shellBase).filePath(name));
            return f.open(QIODevice::ReadOnly) ? f.readAll().trimmed() : QByteArray();
        };

        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrl, cfgPath, /*remoteManaged=*/true);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));

        QJsonObject ackA;
        const int fdA = rawWindowAttach(sock, {{QStringLiteral("remote"), true},
                                               {QStringLiteral("windowLabel"), QStringLiteral("laptop-a (remote)")},
                                               {QStringLiteral("approvalMode"), QStringLiteral("review")},
                                               {QStringLiteral("sandboxApprovalMode"), QStringLiteral("review")}},
                                        ackA);
        QVERIFY(fdA >= 0);
        auto closeA = qScopeGuard([&] { ::close(fdA); });
        QVERIFY(ackA.value(QStringLiteral("ok")).toBool());
        QCOMPARE(readMode(QStringLiteral("approval-mode")), QByteArray("review"));

        QJsonObject ackB;
        const int fdB = rawWindowAttach(sock, {{QStringLiteral("remote"), true},
                                               {QStringLiteral("multiAttach"), true},
                                               {QStringLiteral("windowLabel"), QStringLiteral("desktop-b (remote)")},
                                               {QStringLiteral("approvalMode"), QStringLiteral("ask")},
                                               {QStringLiteral("sandboxApprovalMode"), QStringLiteral("ask")}},
                                        ackB);
        QVERIFY(fdB >= 0);
        auto closeB = qScopeGuard([&] { ::close(fdB); });
        QVERIFY(ackB.value(QStringLiteral("ok")).toBool());
        QVERIFY(ackB.value(QStringLiteral("capabilities")).toArray().contains(QStringLiteral("multi_window")));
        const QJsonObject snapB = ackB.value(QStringLiteral("snapshot")).toObject();
        QCOMPARE(snapB.value(QStringLiteral("approvalMode")).toString(), QStringLiteral("review"));
        QCOMPARE(snapB.value(QStringLiteral("sandboxApprovalMode")).toString(), QStringLiteral("review"));
        QTest::qWait(100);
        QCOMPARE(readMode(QStringLiteral("approval-mode")), QByteArray("review"));

        // B explicitly changes the mode -> host switches, A hears it.
        sendRawWindowUpdate(fdB, {{QStringLiteral("kind"), QStringLiteral("approval_mode")},
                                  {QStringLiteral("mode"), QStringLiteral("ask")},
                                  {QStringLiteral("sandboxMode"), QStringLiteral("auto")}});
        const QJsonObject modeEv = readStateEventOfKind(fdA, QStringLiteral("approval_mode"));
        QCOMPARE(modeEv.value(QStringLiteral("mode")).toString(), QStringLiteral("ask"));
        QCOMPARE(modeEv.value(QStringLiteral("sandboxMode")).toString(), QStringLiteral("auto"));
        QCOMPARE(modeEv.value(QStringLiteral("changedBy")).toString(), QStringLiteral("desktop-b (remote)"));
        QTRY_COMPARE_WITH_TIMEOUT(readMode(QStringLiteral("approval-mode")), QByteArray("ask"), 3000);
        QCOMPARE(readMode(QStringLiteral("approval-mode-sandbox")), QByteArray("auto"));

        // A reconnecting window (same token) with another local default does
        // not change it either.
        QJsonObject ackA2;
        const int fdA2 = rawWindowAttach(sock, {{QStringLiteral("remote"), true},
                                                {QStringLiteral("windowToken"), ackA.value(QStringLiteral("windowToken"))},
                                                {QStringLiteral("windowLabel"), QStringLiteral("laptop-a (remote)")},
                                                {QStringLiteral("approvalMode"), QStringLiteral("bypass")},
                                                {QStringLiteral("sandboxApprovalMode"), QStringLiteral("bypass")}},
                                         ackA2);
        QVERIFY(fdA2 >= 0);
        auto closeA2 = qScopeGuard([&] { ::close(fdA2); });
        QVERIFY(ackA2.value(QStringLiteral("ok")).toBool());
        QCOMPARE(ackA2.value(QStringLiteral("snapshot")).toObject().value(QStringLiteral("approvalMode")).toString(),
                 QStringLiteral("ask"));
        QTest::qWait(100);
        QCOMPARE(readMode(QStringLiteral("approval-mode")), QByteArray("ask"));

        // session_auto_approve from one window also tells the other.
        sendRawWindowUpdate(fdA2, {{QStringLiteral("kind"), QStringLiteral("session_auto_approve")},
                                   {QStringLiteral("enabled"), true}});
        QList<QJsonObject> seenB;
        const QJsonObject autoEv = readStateEventOfKind(fdB, QStringLiteral("approval_mode"), 3000, &seenB);
        QCOMPARE(autoEv.value(QStringLiteral("changedBy")).toString(), QStringLiteral("laptop-a (remote)"));
        const bool sawApprovals = std::any_of(seenB.cbegin(), seenB.cend(), [](const QJsonObject& e) {
            return e.value(QStringLiteral("kind")).toString() == QLatin1String("approvals") &&
                   e.value(QStringLiteral("sessionAutoApprove")).toBool();
        });
        QVERIFY(sawApprovals);
    }

    // 12. Control-socket forward routing: pane_split goes to the window
    //     holding the source pane; pane_read to the size owner; new_tab to
    //     the most recently active window; a window disconnecting fails only
    //     its own pending forwards.
    void multiAttachForwardRouting() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-12-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        winB.setMultiAttach(true);
        QVERIFY2(winB.attach(sock, ctrl, false, 3000), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });

        // Each window records forwarded actions; it answers unless told to hold.
        QStringList gotA, gotB;
        bool holdA = false, holdB = false;
        int heldB = -1;
        const QString newPaneId = QStringLiteral("99999999-aaaa-4bbb-8ccc-dddddddddddd");
        auto answer = [&](DaemonControlClient& win, int reqId, const QJsonObject& req) {
            QJsonObject resp{{QStringLiteral("ok"), true}};
            if (req.value(QStringLiteral("action")).toString() == QLatin1String("pane_split"))
                resp[QStringLiteral("result")] =
                    QJsonObject{{QStringLiteral("pane"), QJsonObject{{QStringLiteral("pane_id"), newPaneId}}}};
            win.sendForwardResponse(reqId, resp);
        };
        QObject::connect(&winA, &DaemonControlClient::forwardRequest, &winA,
                         [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                             gotA << req.value(QStringLiteral("action")).toString();
                             if (!holdA) answer(winA, reqId, req);
                         });
        QObject::connect(&winB, &DaemonControlClient::forwardRequest, &winB,
                         [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                             gotB << req.value(QStringLiteral("action")).toString();
                             if (holdB) heldB = reqId;
                             else answer(winB, reqId, req);
                         });

        // Source pane lives only in B; a shared pane has both, B owning its size.
        const QString srcPane = QStringLiteral("77777777-8888-4999-8aaa-bbbbbbbbbbbb");
        const QString sharedPane = QStringLiteral("88888888-9999-4aaa-8bbb-cccccccccccc");
        const QString aPane = QStringLiteral("aaaaaaaa-1111-4222-8333-444444444444");
        auto spawn = [&](DaemonPty& p, const QString& token, const QString& pane) {
            p.setWindowToken(token);
            p.setSpawnMetadata({{QStringLiteral("paneId"), pane}});
            return p.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                           dir.path(), {}, 80, 24, 0, 0);
        };
        DaemonPty srcB, sharedB, aOnly;
        QVERIFY(spawn(srcB, winB.windowToken(), srcPane));
        QVERIFY(spawn(sharedB, winB.windowToken(), sharedPane));
        QVERIFY(spawn(aOnly, winA.windowToken(), aPane));
        auto closeAll = qScopeGuard([&] {
            srcB.closeSession();
            sharedB.closeSession();
            aOnly.closeSession();
        });
        DaemonPty sharedA;
        sharedA.setWindowToken(winA.windowToken());
        QVERIFY(sharedA.attach(sharedB.sessionId(), 100, 30, 0, 0));
        QCOMPARE(daemon.sizeOwner(sharedB.sessionId()), winB.windowToken());

        // A becomes the most recently active window (focus on its own pane).
        winA.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("focus")}, {QStringLiteral("paneId"), aPane}});
        QTest::qWait(100);

        // new_tab -> most recently active window (A).
        QVERIFY(callControlPumping(ctrl, {{QStringLiteral("action"), QStringLiteral("new_tab")}})
                    .value(QStringLiteral("ok")).toBool());
        QCOMPARE(gotA, QStringList{QStringLiteral("new_tab")});
        QVERIFY(gotB.isEmpty());

        // pane_split of a pane only B holds -> B, though A is more recent.
        const QJsonObject split = callControlPumping(ctrl, {{QStringLiteral("action"), QStringLiteral("pane_split")},
                                                            {QStringLiteral("pane_id"), srcPane},
                                                            {QStringLiteral("direction"), QStringLiteral("right")}});
        QVERIFY2(split.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(split).toJson()));
        QCOMPARE(gotB, QStringList{QStringLiteral("pane_split")});
        QCOMPARE(gotA.size(), 1);

        // pane_read of the shared pane -> its size owner (B), not the active A.
        QVERIFY(callControlPumping(ctrl, {{QStringLiteral("action"), QStringLiteral("pane_read")},
                                          {QStringLiteral("pane_id"), sharedPane}})
                    .value(QStringLiteral("ok")).toBool());
        QCOMPARE(gotB, (QStringList{QStringLiteral("pane_split"), QStringLiteral("pane_read")}));
        QCOMPARE(gotA.size(), 1);

        // Pending forwards on both windows; A disconnects -> only A's fails.
        holdA = holdB = true;
        QFuture<QJsonObject> toA = QtConcurrent::run([ctrl] {
            return sendIpcSync(ctrl, {{QStringLiteral("action"), QStringLiteral("focus_attention")}}, 8000);
        });
        QFuture<QJsonObject> toB = QtConcurrent::run([ctrl, sharedPane] {
            return sendIpcSync(ctrl, {{QStringLiteral("action"), QStringLiteral("pane_read")},
                                      {QStringLiteral("pane_id"), sharedPane}},
                               8000);
        });
        QTRY_VERIFY_WITH_TIMEOUT(gotA.size() == 2 && gotB.size() == 3 && heldB > 0, 3000);
        winA.detach();
        QTRY_VERIFY_WITH_TIMEOUT(toA.isFinished(), 3000);
        QCOMPARE(toA.result().value(QStringLiteral("ok")).toBool(true), false);
        QTest::qWait(150);
        QVERIFY(!toB.isFinished());
        winB.sendForwardResponse(heldB, {{QStringLiteral("ok"), true}, {QStringLiteral("result"), QJsonObject{}}});
        QTRY_VERIFY_WITH_TIMEOUT(toB.isFinished(), 3000);
        QVERIFY(toB.result().value(QStringLiteral("ok")).toBool());
    }

    // cortland-ctl verify: verify_run goes to the window holding the pane,
    // named by id or name, with `wait` as given; without a pane it's refused.
    void verifyRunForwardsToThePanesWindow() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-vr-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient win;
        QVERIFY2(win.attach(sock, ctrl, false, 3000), qPrintable(win.lastError()));
        auto detach = qScopeGuard([&] { win.detach(); });
        QList<QJsonObject> got;
        QObject::connect(&win, &DaemonControlClient::forwardRequest, &win,
                         [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                             got << req;
                             win.sendForwardResponse(
                                 reqId, {{QStringLiteral("ok"), true},
                                         {QStringLiteral("result"),
                                          QJsonObject{{QStringLiteral("status"), QStringLiteral("done")},
                                                      {QStringLiteral("failed"), 1}}}});
                         });

        const QString paneId = QStringLiteral("abababab-1111-4222-8333-444444444444");
        DaemonPty pty;
        pty.setWindowToken(win.windowToken());
        pty.setSpawnMetadata({{QStringLiteral("paneId"), paneId}});
        QVERIFY(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                          dir.path(), {}, 80, 24, 0, 0));
        auto close = qScopeGuard([&] { pty.closeSession(); });

        const QJsonObject r = callControlPumping(ctrl, {{QStringLiteral("action"), QStringLiteral("verify_run")},
                                                        {QStringLiteral("pane_id"), paneId.toUpper()},
                                                        {QStringLiteral("wait"), true}});
        QVERIFY2(r.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(r).toJson()));
        QCOMPARE(r.value(QStringLiteral("result")).toObject().value(QStringLiteral("failed")).toInt(), 1);
        QCOMPARE(got.size(), 1);
        QCOMPARE(got[0].value(QStringLiteral("action")).toString(), QStringLiteral("verify_run"));
        QCOMPARE(got[0].value(QStringLiteral("pane_id")).toString(), paneId);
        QVERIFY(got[0].value(QStringLiteral("wait")).toBool());

        // From outside any pane, with none named.
        const QJsonObject none = callControlPumping(ctrl, {{QStringLiteral("action"), QStringLiteral("verify_run")}});
        QVERIFY(!none.value(QStringLiteral("ok")).toBool(true));
        QVERIFY(none.value(QStringLiteral("error")).toString().contains(QStringLiteral("needs a pane")));
        QCOMPARE(got.size(), 1);
    }

    // 13. Live upgrade with two attached windows: A and B attached
    //     side by side -> --takeover upgrade -> both reconnect without
    //     already_attached, keeping the remote approval mode and the size owner.
    void multiAttachLiveUpgrade() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-13-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        const QString shellBase = dir.filePath(QStringLiteral("shellbase"));
        QVERIFY(QDir().mkpath(shellBase));
        shellintegration::setBaseDirectory(shellBase);
        auto restoreBase = qScopeGuard([&] { shellintegration::setBaseDirectory(QString()); });
        DaemonPty::setSocketPathOverride(sock);

        auto oldDaemon = std::make_unique<TestDaemon>(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                      cortlandd::kMaxRetainedExitedSessions, ctrl, cfgPath,
                                                      /*remoteManaged=*/true);
        oldDaemon->setBuildIdForTest(QStringLiteral("0.1.0-old-4b"));
        QVERIFY2(oldDaemon->listen(), qPrintable(oldDaemon->lastError()));

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("laptop-a (local)"));
        winA.setMultiAttach(true);
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desktop-b (local)"));
        winB.setMultiAttach(true);
        QVERIFY2(winB.attach(sock, ctrl, false, 3000), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });
        const QString tokenA = winA.windowToken();
        const QString tokenB = winB.windowToken();

        // A explicitly picks review on the host.
        winA.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("approval_mode")},
                               {QStringLiteral("mode"), QStringLiteral("review")},
                               {QStringLiteral("sandboxMode"), QStringLiteral("review")}});

        DaemonPty ptyA;
        ptyA.setWindowToken(tokenA);
        QByteArray outA;
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo UPGRADE_4B; cat")},
                            dir.path(), {}, 100, 30, 0, 0),
                 qPrintable(ptyA.lastError()));
        const QString sid = ptyA.sessionId();
        const pid_t childPid = ptyA.pid();
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("UPGRADE_4B"), 3000);
        DaemonPty ptyB;
        ptyB.setWindowToken(tokenB);
        QByteArray outB;
        QObject::connect(&ptyB, &PtyBackend::output, &ptyB, [&](const QByteArray& d) { outB.append(d); });
        QVERIFY2(ptyB.attach(sid, 90, 25, 0, 0), qPrintable(ptyB.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(outB.contains("UPGRADE_4B"), 3000);
        ptyB.write("B_OWNS\n");
        QTRY_COMPARE_WITH_TIMEOUT(oldDaemon->ptySize(sid), qMakePair(90, 25), 3000);
        QCOMPARE(oldDaemon->sizeOwner(sid), tokenB);

        QSignalSpy reattachedA(&winA, &DaemonControlClient::reattached);
        QSignalSpy reattachedB(&winB, &DaemonControlClient::reattached);
        QSignalSpy disconnectedA(&winA, &DaemonControlClient::disconnected);
        QSignalSpy disconnectedB(&winB, &DaemonControlClient::disconnected);

        auto newDaemon = std::make_unique<TestDaemon>(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                                                      cortlandd::kMaxRetainedExitedSessions, ctrl, cfgPath,
                                                      /*remoteManaged=*/true);
        newDaemon->setBuildIdForTest(QStringLiteral("0.1.0-new-4b"));
        bool handedOff = false;
        QMetaObject::invokeMethod(
            newDaemon->server, [&] { handedOff = newDaemon->server->takeoverAndListen(); },
            Qt::BlockingQueuedConnection);
        QVERIFY2(handedOff, qPrintable(newDaemon->lastError()));
        oldDaemon.reset();

        QTRY_VERIFY_WITH_TIMEOUT(reattachedA.count() >= 1 && reattachedB.count() >= 1, 8000);
        QVERIFY(winA.isAttached() && winB.isAttached());
        QVERIFY(!winA.alreadyAttached() && !winB.alreadyAttached());
        QCOMPARE(disconnectedA.count(), 0);
        QCOMPARE(disconnectedB.count(), 0);
        QCOMPARE(winA.windowToken(), tokenA);
        QCOMPARE(winB.windowToken(), tokenB);
        QCOMPARE(winB.snapshot().value(QStringLiteral("approvalMode")).toString(), QStringLiteral("review"));
        QCOMPARE(winA.snapshot().value(QStringLiteral("approvalMode")).toString(), QStringLiteral("review"));
        QVERIFY(processAlive(childPid));

        // Both PTYs are back; B still owns the size.
        ptyB.write("POST_UPGRADE_B\n");
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("POST_UPGRADE_B") && outB.contains("POST_UPGRADE_B"), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(newDaemon->sizeOwner(sid), tokenB, 3000);
        QCOMPARE(newDaemon->ptySize(sid), qMakePair(90, 25));
        ptyB.closeSession();
    }

    // 14. Security and isolation: a sandboxed pane cannot reach
    //     cortlandd.sock; an oversized, control-character windowLabel is
    //     sanitized; windowToken never appears in window_list,
    //     attachedWindow, or snapshot.windows.
    void multiAttachSecurityAndIsolation() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-14-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));

        // Sandboxed panes get the daemon socket masked and its env unset.
        Sandbox::Options opts;
        opts.homeDir = dir.filePath(QStringLiteral("home"));
        QDir().mkpath(opts.homeDir);
        opts.workspaceRoot = dir.filePath(QStringLiteral("ws"));
        QDir().mkpath(opts.workspaceRoot);
        opts.extraReadWrite = {dir.path()};
        opts.daemonSocketPath = sock;
        opts.unsetEnv = Sandbox::envToUnset({QStringLiteral("CORTLAND_DAEMON_SOCKET")});
        QVERIFY(opts.unsetEnv.contains(QStringLiteral("CORTLAND_DAEMON_SOCKET")));
        const QStringList args =
            Sandbox::buildArgs(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("true")}, opts);
        bool masked = false;
        for (int i = 0; i + 2 < args.size(); ++i) {
            if (args[i] == QLatin1String("--ro-bind") && args[i + 1] == QLatin1String("/dev/null") && args[i + 2] == sock)
                masked = true;
        }
        QVERIFY2(masked, qPrintable(args.join(' ')));

        const QString longLabel = QStringLiteral("evil\x1b[31m\x07\nwindow ") + QString(200, QLatin1Char('x'));
        QJsonObject ackA;
        const int fdA = rawWindowAttach(sock, {{QStringLiteral("windowLabel"), longLabel}}, ackA);
        QVERIFY(fdA >= 0);
        auto closeA = qScopeGuard([&] { ::close(fdA); });
        QVERIFY(ackA.value(QStringLiteral("ok")).toBool());
        const QString tokenA = ackA.value(QStringLiteral("windowToken")).toString();
        QVERIFY(!tokenA.isEmpty());

        // A window without multiAttach sees A's sanitized label, never its token.
        QJsonObject rejC;
        const int fdC = rawWindowAttach(sock, {{QStringLiteral("windowLabel"), QStringLiteral("c")}}, rejC);
        QVERIFY(fdC >= 0);
        ::close(fdC);
        QCOMPARE(rejC.value(QStringLiteral("ok")).toBool(true), false);
        QCOMPARE(rejC.value(QStringLiteral("supportsMultiAttach")).toBool(), true);
        const QString shownLabel =
            rejC.value(QStringLiteral("attachedWindow")).toObject().value(QStringLiteral("label")).toString();
        QVERIFY(shownLabel.size() <= 64);
        QVERIFY(shownLabel.startsWith(QStringLiteral("evil")));
        for (const QChar c : shownLabel) QVERIFY2(c.unicode() >= 0x20 && c.unicode() != 0x7f, qPrintable(shownLabel));
        QVERIFY(!QJsonDocument(rejC).toJson().contains(tokenA.toUtf8()));

        QJsonObject ackB;
        const int fdB = rawWindowAttach(sock, {{QStringLiteral("windowLabel"), QStringLiteral("b")},
                                               {QStringLiteral("multiAttach"), true}},
                                        ackB);
        QVERIFY(fdB >= 0);
        auto closeB = qScopeGuard([&] { ::close(fdB); });
        QVERIFY(ackB.value(QStringLiteral("ok")).toBool());
        const QString tokenB = ackB.value(QStringLiteral("windowToken")).toString();
        // B's snapshot lists both windows by id and label only.
        const QJsonArray windows = ackB.value(QStringLiteral("snapshot")).toObject().value(QStringLiteral("windows")).toArray();
        QCOMPARE(windows.size(), 2);
        const QByteArray windowsJson = QJsonDocument(windows).toJson();
        QVERIFY(!windowsJson.contains(tokenA.toUtf8()));
        QVERIFY(!windowsJson.contains(tokenB.toUtf8()));
        for (const QJsonValue& v : windows) {
            QVERIFY(!v.toObject().contains(QStringLiteral("windowToken")));
            QVERIFY(v.toObject().value(QStringLiteral("label")).toString().size() <= 64);
        }

        // A's window_list event: sanitized labels, no tokens.
        const QJsonObject list = readStateEventOfKind(fdA, QStringLiteral("window_list"));
        QCOMPARE(list.value(QStringLiteral("windows")).toArray().size(), 2);
        const QByteArray listJson = QJsonDocument(list).toJson();
        QVERIFY(!listJson.contains(tokenA.toUtf8()));
        QVERIFY(!listJson.contains(tokenB.toUtf8()));
        QVERIFY(!listJson.contains("\\u001b"));
    }

    // Same-window reattach: one window token, two PTY connections attach the
    // same session in turn -> only the second stays attached and gets output
    // (attachedCount 1), and it keeps the window's size ownership.
    void multiAttachSameWindowReattachReplacesStale() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4b-same-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });

        DaemonPty owner;
        owner.setWindowToken(winA.windowToken());
        QVERIFY2(owner.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo SAME_INIT; cat")},
                             dir.path(), {}, 80, 24, 0, 0),
                 qPrintable(owner.lastError()));
        const QString sid = owner.sessionId();

        DaemonPty first;
        first.setWindowToken(winA.windowToken());
        QByteArray outFirst;
        QObject::connect(&first, &PtyBackend::output, &first, [&](const QByteArray& d) { outFirst.append(d); });
        QVERIFY2(first.attach(sid, 100, 30, 0, 0), qPrintable(first.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(outFirst.contains("SAME_INIT"), 3000);

        DaemonPty second;
        second.setWindowToken(winA.windowToken());
        QByteArray outSecond;
        QObject::connect(&second, &PtyBackend::output, &second, [&](const QByteArray& d) { outSecond.append(d); });
        QVERIFY2(second.attach(sid, 90, 25, 0, 0), qPrintable(second.lastError()));
        auto killSession = qScopeGuard([&] { second.closeSession(); });
        QTRY_VERIFY_WITH_TIMEOUT(outSecond.contains("SAME_INIT"), 3000);

        QJsonArray listed;
        QVERIFY(DaemonPty::listSessions(listed, sock));
        QCOMPARE(listed.size(), 1);
        QCOMPARE(listed.first().toObject().value(QStringLiteral("attachedCount")).toInt(), 1);
        QCOMPARE(daemon.sizeOwner(sid), winA.windowToken());
        QCOMPARE(daemon.ptySize(sid), qMakePair(90, 25));

        outFirst.clear();
        second.write("ONLY_SECOND\n");
        QTRY_VERIFY_WITH_TIMEOUT(outSecond.contains("ONLY_SECOND"), 3000);
        QTest::qWait(200);
        QVERIFY(!outFirst.contains("ONLY_SECOND"));
        // The replaced connection's input no longer reaches the PTY.
        first.write("FROM_STALE\n");
        QTest::qWait(200);
        QVERIFY(!outSecond.contains("FROM_STALE"));
    }

    // 4a follow-up: a pane whose Spawn was rejected as displaced (another
    // window took over at that moment) spawns again on take-back instead of
    // staying paused with no session.
    void takeoverDisplacedSpawnRespawnsOnTakeBack() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4a-respawn-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        // Panes use the window's token by default, as in the app.
        DaemonPty::setDefaultWindowToken(winA.windowToken());

        DaemonControlClient winB;
        QVERIFY2(winB.attach(sock, ctrl, false, 3000, /*takeover=*/true), qPrintable(winB.lastError()));
        auto detachB = qScopeGuard([&] { winB.detach(); });
        QTRY_VERIFY_WITH_TIMEOUT(winA.isDisplaced(), 3000);

        // A's pane spawns with A's stale token: rejected as displaced, paused.
        DaemonPty pane;
        QSignalSpy started(&pane, &DaemonPty::started);
        QSignalSpy failed(&pane, &DaemonPty::startFailed);
        QByteArray out;
        QObject::connect(&pane, &PtyBackend::output, &pane, [&](const QByteArray& d) { out.append(d); });
        pane.startAsync(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo RESPAWNED; cat")},
                        dir.path(), {}, 80, 24, 640, 384);
        QTRY_VERIFY_WITH_TIMEOUT(pane.isPaused(), 3000);
        QCOMPARE(started.count(), 0);
        QCOMPARE(failed.count(), 0);
        QVERIFY(pane.sessionId().isEmpty());
        QCOMPARE(daemon.sessionCount(), 0);

        // A takes back: the pane spawns its session now.
        QSignalSpy tookBack(&winA, &DaemonControlClient::takeoverFinished);
        winA.startTakeover(3000);
        QTRY_COMPARE_WITH_TIMEOUT(tookBack.count(), 1, 5000);
        QVERIFY(tookBack.first().at(0).toBool());
        DaemonPty::setDefaultWindowToken(winA.windowToken());
        pane.resumeFromDisplacement();
        QTRY_COMPARE_WITH_TIMEOUT(started.count(), 1, 5000);
        QVERIFY(!pane.isPaused());
        QVERIFY(!pane.sessionId().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("RESPAWNED"), 3000);
        QCOMPARE(daemon.sessionCount(), 1);
        pane.closeSession();
        QTRY_COMPARE_WITH_TIMEOUT(daemon.sessionCount(), 0, 3000);
    }

    // Step 4c: the second window picks Attach alongside from the prompt
    // (asynchronously); a session opened in A is listed in B, not opened;
    // B viewing it learns A's size (with A's window id), focus moves the
    // size, and B leaving gives it back to A.
    void multiWindowUxAlongsideListingAndSizes() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4c-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        winA.setWindowLabel(QStringLiteral("desk (local)"));
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        MultiWindowState mwA;
        mwA.setSelf(winA.windowId(), winA.windowLabel());
        mwA.applySnapshot(winA.snapshot());
        QCOMPARE(mwA.otherWindowCount(), 0);
        QObject::connect(&winA, &DaemonControlClient::stateEvent, &mwA,
                         [&](const QJsonObject& e) { mwA.applyStateEvent(e); });

        // Same label on purpose: two windows on one host look alike, and
        // only the window id tells them apart.
        DaemonControlClient winB;
        winB.setWindowLabel(QStringLiteral("desk (local)"));
        QVERIFY(!winB.attach(sock, ctrl, false, 3000));
        QVERIFY(winB.alreadyAttached());
        QVERIFY(winB.supportsTakeover());
        QVERIFY(winB.supportsMultiAttach());
        QCOMPARE(winB.conflictWindowLabel(), QStringLiteral("desk (local)"));
        QSignalSpy alongside(&winB, &DaemonControlClient::alongsideFinished);
        QSignalSpy tookOver(&winB, &DaemonControlClient::takeoverFinished);
        winB.startAttachAlongside(3000);
        QVERIFY(winB.alongsideBusy());
        QTRY_COMPARE_WITH_TIMEOUT(alongside.count(), 1, 5000);
        auto detachB = qScopeGuard([&] { winB.detach(); });
        QCOMPARE(alongside.first().at(0).toBool(), true);
        QCOMPARE(alongside.first().at(1).toString(), QStringLiteral("desk (local)"));
        QCOMPARE(tookOver.count(), 0);
        QVERIFY(!winB.alongsideBusy());
        QVERIFY(winB.attachedAlongside());
        QVERIFY(winB.multiAttach());
        QVERIFY(!winB.displacedPrevious());
        QVERIFY(!winA.isDisplaced());
        QVERIFY(!winB.windowId().isEmpty() && winB.windowId() != winA.windowId());

        MultiWindowState mwB;
        mwB.setSelf(winB.windowId(), winB.windowLabel());
        mwB.applySnapshot(winB.snapshot());
        QObject::connect(&winB, &DaemonControlClient::stateEvent, &mwB,
                         [&](const QJsonObject& e) { mwB.applyStateEvent(e); });
        // Each window sees exactly one other.
        QCOMPARE(mwB.otherWindowCount(), 1);
        QCOMPARE(mwB.windowsSummary(), QStringLiteral("2 windows"));
        QTRY_COMPARE_WITH_TIMEOUT(mwA.otherWindowCount(), 1, 3000);
        QCOMPARE(mwA.otherWindows().first().toMap().value(QStringLiteral("windowId")).toString(), winB.windowId());

        // A opens a session: B lists it and opens nothing.
        const QString paneId = QStringLiteral("4c4c4c4c-1111-4222-8333-444444444444");
        DaemonPty ptyA;
        ptyA.setWindowToken(winA.windowToken());
        ptyA.setSpawnMetadata({{QStringLiteral("paneId"), paneId}, {QStringLiteral("name"), QStringLiteral("builder")}});
        QByteArray outA;
        QObject::connect(&ptyA, &PtyBackend::output, &ptyA, [&](const QByteArray& d) { outA.append(d); });
        QVERIFY2(ptyA.start(QStringLiteral("/bin/sh"),
                            {QStringLiteral("-c"), QStringLiteral("echo UX_READY; while :; do sleep 0.05; done")},
                            dir.path(), {}, 120, 40, 0, 0),
                 qPrintable(ptyA.lastError()));
        const QString sid = ptyA.sessionId();
        QTRY_VERIFY_WITH_TIMEOUT(outA.contains("UX_READY"), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(mwB.openedElsewhere().size(), 1, 3000);
        const QVariantMap listed = mwB.openedElsewhere().first().toMap();
        QCOMPARE(listed.value(QStringLiteral("sessionId")).toString(), sid);
        QCOMPARE(listed.value(QStringLiteral("paneId")).toString(), paneId);
        QCOMPARE(listed.value(QStringLiteral("label")).toString(), QStringLiteral("builder"));
        QVERIFY(mwA.openedElsewhere().isEmpty());
        QCOMPARE(daemon.sessionCount(), 1);

        // B opens it on request: B attaches as a non-owner and learns A's size.
        const QVariantMap taken = mwB.takeOpenedElsewhere(sid);
        QCOMPARE(taken.value(QStringLiteral("sessionId")).toString(), sid);
        QVERIFY(mwB.openedElsewhere().isEmpty());
        auto ptyB = std::make_unique<DaemonPty>();
        ptyB->setWindowToken(winB.windowToken());
        QVERIFY2(ptyB->attach(sid, 80, 24, 0, 0), qPrintable(ptyB->lastError()));
        QCOMPARE(daemon.sizeOwner(sid), winA.windowToken());
        QTRY_VERIFY_WITH_TIMEOUT(mwB.foreignSize(sid).has_value(), 3000);
        QCOMPARE(mwB.foreignSize(sid)->cols, 120);
        QCOMPARE(mwB.foreignSize(sid)->rows, 40);
        QCOMPARE(mwB.foreignSize(sid)->ownerWindowId, winA.windowId());
        QCOMPARE(MultiWindowState::sizeBadgeText(*mwB.foreignSize(sid)), QStringLiteral("120x40, sized by desk (local)"));
        QVERIFY(!mwA.foreignSize(sid).has_value());

        // B focuses the pane: B owns it; A now sees B's size.
        winB.sendWindowUpdate({{QStringLiteral("kind"), QStringLiteral("focus")}, {QStringLiteral("paneId"), paneId}});
        QTRY_COMPARE_WITH_TIMEOUT(daemon.ptySize(sid), qMakePair(80, 24), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(!mwB.foreignSize(sid).has_value(), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(mwA.foreignSize(sid).has_value(), 3000);
        QCOMPARE(mwA.foreignSize(sid)->cols, 80);
        QCOMPARE(mwA.foreignSize(sid)->ownerWindowId, winB.windowId());

        // B's pane goes away: A owns it again and drops the override.
        ptyB.reset();
        QTRY_COMPARE_WITH_TIMEOUT(daemon.ptySize(sid), qMakePair(120, 40), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(!mwA.foreignSize(sid).has_value(), 3000);

        // B leaves: A's indicator goes away.
        winB.detach();
        QTRY_COMPARE_WITH_TIMEOUT(mwA.otherWindowCount(), 0, 3000);
        ptyA.closeSession();
        QTRY_COMPARE_WITH_TIMEOUT(daemon.sessionCount(), 0, 3000);
    }

    // Step 4c: what the prompt reads. A 4b daemon offers both choices; a
    // daemon without takeover (Step 3d) offers neither, and the window
    // shows the update message instead.
    void multiWindowUxPromptChoices() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-4c-old-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrl = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon daemon(sock, 30000, cortlandd::kDefaultExitedRetentionMs,
                          cortlandd::kMaxRetainedExitedSessions, ctrl);
        QVERIFY2(daemon.listen(), qPrintable(daemon.lastError()));
        DaemonPty::setSocketPathOverride(sock);

        DaemonControlClient winA;
        QVERIFY2(winA.attach(sock, ctrl, false, 3000), qPrintable(winA.lastError()));
        auto detachA = qScopeGuard([&] { winA.detach(); });
        DaemonControlClient winB;
        QVERIFY(!winB.attach(sock, ctrl, false, 3000));
        QVERIFY(winB.alreadyAttached());
        // The rejection the prompt reads: a 4b daemon offers both choices.
        QVERIFY(winB.property("takeoverSupported").toBool());
        QVERIFY(winB.property("multiAttachSupported").toBool());

        daemon.setDisableTakeoverForTest(true);
        DaemonControlClient winC;
        QVERIFY(!winC.attach(sock, ctrl, false, 3000));
        QVERIFY(winC.alreadyAttached());
        QVERIFY(!winC.property("takeoverSupported").toBool());
        QVERIFY(!winC.property("multiAttachSupported").toBool());
    }

    // ---- cortlandd hardening (tfg49) ----------------------------------------

    static bool invokeOn(cortlandd::DaemonServer* server, const std::function<bool()>& fn) {
        bool out = false;
        QMetaObject::invokeMethod(server, [&] { out = fn(); }, Qt::BlockingQueuedConnection);
        return out;
    }

    static int bindRawListener(const QString& path, int backlog) {
        const QByteArray encoded = QFile::encodeName(path);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0 || ::listen(fd, backlog) < 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    }

    // 1. The daemon's socket directory must be ours alone, the /tmp fallback
    //    lives in the per-user directory, and a client refuses a socket served
    //    by another uid.
    void socketDirMustBePrivateAndPeerSameUser() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-priv-XXXXXX"));
        QVERIFY(dir.isValid());
        struct stat st {};

        // A missing directory is created 0700.
        const QString fresh = dir.filePath(QStringLiteral("fresh/sub"));
        {
            TestDaemon server(fresh + QStringLiteral("/d.sock"));
            QVERIFY2(server.listen(), qPrintable(server.lastError()));
        }
        QCOMPARE(::lstat(QFile::encodeName(fresh).constData(), &st), 0);
        QCOMPARE(int(st.st_mode & 0777), 0700);

        // An existing directory other users can write is refused, not chmodded.
        const QString open = dir.filePath(QStringLiteral("open"));
        QVERIFY(QDir().mkdir(open));
        QCOMPARE(::chmod(QFile::encodeName(open).constData(), 0777), 0);
        {
            TestDaemon server(open + QStringLiteral("/d.sock"));
            QVERIFY(!server.listen());
            QVERIFY2(server.lastError().contains(QStringLiteral("writable by other users")),
                     qPrintable(server.lastError()));
        }
        QCOMPARE(::lstat(QFile::encodeName(open).constData(), &st), 0);
        QCOMPARE(int(st.st_mode & 0777), 0777);
        QVERIFY(!QFileInfo::exists(open + QStringLiteral("/d.sock")));

        // A symlinked directory is refused, for listen and takeover alike.
        const QString real = dir.filePath(QStringLiteral("real"));
        QVERIFY(QDir().mkdir(real));
        const QString link = dir.filePath(QStringLiteral("link"));
        QVERIFY(QFile::link(real, link));
        {
            TestDaemon server(link + QStringLiteral("/d.sock"));
            QVERIFY(!server.listen());
            QVERIFY2(server.lastError().contains(QStringLiteral("symlink")), qPrintable(server.lastError()));
            QVERIFY(!invokeOn(server.server, [&] { return server.server->takeoverAndListen(); }));
        }
        QVERIFY(!QFileInfo::exists(real + QStringLiteral("/d.sock")));

        // The hashed fallback for an over-long control socket path is no longer
        // loose in /tmp, where another user could bind it first.
        const QString longCtrl =
            QStringLiteral("/tmp/") + QString(110, QLatin1Char('a')) + QStringLiteral("/cortland.sock");
        const QString fallback = cortlandd::resolveSocketPath(longCtrl, QString(),
                                                              QStringLiteral("/home/u/.config/cortland/cortland.sock"),
                                                              QStringLiteral("/run/user/1000"));
        QVERIFY2(fallback.startsWith(QStringLiteral("/tmp/cortland-%1/cortlandd-").arg(quint64(::getuid()))),
                 qPrintable(fallback));
        QVERIFY(QFile::encodeName(fallback).size() <= cortlandd::kMaxUnixSocketPathBytes);

        // SO_PEERCRED check used by clients and the takeover client.
        int sv[2] = {-1, -1};
        QCOMPARE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv), 0);
        QVERIFY(cortlandd::peerUidMatches(sv[0]));
        QVERIFY(!cortlandd::peerUidMatches(sv[0], ::getuid() + 1));
        ::close(sv[0]);
        ::close(sv[1]);
    }

    // 4a. A live daemon whose accept backlog is full (connect: EAGAIN) is not
    //     stale: its socket must not be unlinked from under it.
    void staleCheckKeepsLiveDaemonWithFullBacklog() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-backlog-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        const int lfd = bindRawListener(sock, 0);
        QVERIFY(lfd >= 0);
        QList<int> clients;
        bool full = false;
        for (int i = 0; i < 64 && !full; ++i) {
            const int c = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            const QByteArray enc = QFile::encodeName(sock);
            std::memcpy(addr.sun_path, enc.constData(), size_t(enc.size()));
            if (::connect(c, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0 && errno == EAGAIN) full = true;
            clients << c;
        }
        auto cleanup = qScopeGuard([&] {
            for (int c : clients) ::close(c);
            ::close(lfd);
        });
        QVERIFY2(full, "could not fill the listen backlog");
        struct stat before {};
        QCOMPARE(::lstat(QFile::encodeName(sock).constData(), &before), 0);

        TestDaemon server(sock);
        QVERIFY(!server.listen());
        QVERIFY2(server.lastError().contains(QStringLiteral("already listening")), qPrintable(server.lastError()));
        struct stat after {};
        QCOMPARE(::lstat(QFile::encodeName(sock).constData(), &after), 0);
        QCOMPARE(after.st_ino, before.st_ino);
    }

    static void startOldDaemonWithSession(const QString& sock, const QString& dirPath, TakeoverFixture& fx) {
        fx.oldDaemon = std::make_unique<TestDaemon>(sock);
        fx.oldDaemon->setBuildIdForTest(QStringLiteral("0.1.0-old-hardening"));
        QVERIFY2(fx.oldDaemon->listen(), qPrintable(fx.oldDaemon->lastError()));
        DaemonPty::setSocketPathOverride(sock);
        DaemonPty pty;  // detaches when it goes out of scope; the session stays
        QByteArray out;
        QObject::connect(&pty, &PtyBackend::output, &pty, [&](const QByteArray& d) { out.append(d); });
        QVERIFY2(pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("echo TK_LIVE; cat")},
                           dirPath, {}, 80, 24, 0, 0),
                 qPrintable(pty.lastError()));
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("TK_LIVE"), 3000);
        fx.sid = pty.sessionId();
        fx.childPid = pty.pid();
    }

    static void verifySessionUsable(const QString& sid) {
        DaemonPty again;
        QByteArray out;
        QObject::connect(&again, &PtyBackend::output, &again, [&](const QByteArray& d) { out.append(d); });
        QVERIFY2(again.attach(sid, 80, 24, 0, 0), qPrintable(again.lastError()));
        again.write("AFTER_TAKEOVER\n");
        QTRY_VERIFY_WITH_TIMEOUT(out.contains("AFTER_TAKEOVER"), 5000);
        again.closeSession();
    }

    // 4b. Something binds the socket path in the gap between the old daemon's
    //     unlink and the new daemon's bind: the new daemon renames its
    //     pre-bound listener over it and keeps every adopted session.
    void takeoverRenamesOverSquatterAndKeepsSessions() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-tk-sq-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        TakeoverFixture fx;
        startOldDaemonWithSession(sock, dir.path(), fx);
        if (QTest::currentTestFailed()) return;

        auto newDaemon = std::make_unique<TestDaemon>(sock);
        newDaemon->setBuildIdForTest(QStringLiteral("0.1.0-new-hardening"));
        int squatFd = -1;
        newDaemon->server->setAfterHandoffCommitHookForTest([&] { squatFd = bindRawListener(sock, 4); });
        auto closeSquatter = qScopeGuard([&] {
            if (squatFd >= 0) ::close(squatFd);
        });
        const bool handedOff = invokeOn(newDaemon->server, [&] { return newDaemon->server->takeoverAndListen(); });
        QVERIFY2(handedOff, qPrintable(newDaemon->lastError()));
        QVERIFY(squatFd >= 0);
        fx.oldDaemon.reset();

        QVERIFY(invokeOn(newDaemon->server, [&] { return newDaemon->server->isListening(); }));
        QVERIFY(invokeOn(newDaemon->server, [&] { return newDaemon->server->sessionCount() == 1; }));
        QVERIFY(processAlive(fx.childPid));
        QVERIFY(QDir(dir.path()).entryList({QStringLiteral(".takeover-*")}, QDir::System | QDir::Hidden).isEmpty());
        verifySessionUsable(fx.sid);
    }

    // 4c. If the new daemon cannot take the socket path at all after the
    //     commit, it still adopts every session (never closes their PTYs) and
    //     keeps retrying until the path frees up.
    void takeoverKeepsSessionsWhenSocketPathStaysBusy() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-tk-busy-%1-XXXXXX").arg(quint64(::getpid())));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        TakeoverFixture fx;
        startOldDaemonWithSession(sock, dir.path(), fx);
        if (QTest::currentTestFailed()) return;

        auto newDaemon = std::make_unique<TestDaemon>(sock);
        newDaemon->setBuildIdForTest(QStringLiteral("0.1.0-new-hardening"));
        int squatFd = -1;
        const QString tempSock = dir.filePath(QStringLiteral(".takeover-%1.sock").arg(quint64(::getpid())));
        newDaemon->server->setAfterHandoffCommitHookForTest([&] {
            // The pre-bound listener disappears (rename fails) and a live
            // listener holds the real path (listen() fails).
            ::unlink(QFile::encodeName(tempSock).constData());
            squatFd = bindRawListener(sock, 4);
        });
        auto closeSquatter = qScopeGuard([&] {
            if (squatFd >= 0) ::close(squatFd);
        });
        const bool handedOff = invokeOn(newDaemon->server, [&] { return newDaemon->server->takeoverAndListen(); });
        QVERIFY2(handedOff, qPrintable(newDaemon->lastError()));
        fx.oldDaemon.reset();
        QVERIFY(squatFd >= 0);

        QVERIFY(!invokeOn(newDaemon->server, [&] { return newDaemon->server->isListening(); }));
        QVERIFY(invokeOn(newDaemon->server, [&] { return newDaemon->server->sessionCount() == 1; }));
        QTest::qWait(200);
        QVERIFY(processAlive(fx.childPid));

        // The squatter goes away: the daemon binds the path on its own.
        ::close(squatFd);
        squatFd = -1;
        QTRY_VERIFY_WITH_TIMEOUT(invokeOn(newDaemon->server, [&] { return newDaemon->server->isListening(); }), 5000);
        verifySessionUsable(fx.sid);
    }

    // 5a. Closing a pane while it is still attaching kills the session it was
    //     attaching to (no m_sessionId yet, so nothing else would).
    void closingAttachingPaneKillsSession() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-close-attach-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        TestDaemon server(sock);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        QString sid;
        pid_t child = 0;
        {
            DaemonPty first;
            QVERIFY2(first.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")},
                                 dir.path(), {}, 80, 24, 0, 0),
                     qPrintable(first.lastError()));
            sid = first.sessionId();
            child = first.pid();
        }
        QVERIFY(processAlive(child));

        // Hold the daemon thread so the attach can't complete before the close.
        QMetaObject::invokeMethod(server.server, [] { QThread::msleep(400); }, Qt::QueuedConnection);
        DaemonPty pane;
        pane.attachAsync(sid, 80, 24, 0, 0);
        QVERIFY(pane.connecting());
        QVERIFY(pane.sessionId().isEmpty());
        pane.closeSession();
        QTRY_VERIFY_WITH_TIMEOUT(!processAlive(child), 5000);
    }

    // 5b. Closing a pane after its Spawn is on the wire but before Spawned
    //     arrives: the start worker still reads the reply and kills the new
    //     session on the same connection.
    void closingSpawningPaneKillsSessionOnceSpawnIsSent() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-close-spawn-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("d.sock"));
        const int lfd = bindRawListener(sock, 4);
        QVERIFY(lfd >= 0);
        DaemonPty::setSocketPathOverride(sock);
        DaemonPty::setAutoStartEnabled(false);
        auto restore = qScopeGuard([&] {
            DaemonPty::setAutoStartEnabled(true);
            ::close(lfd);
        });

        std::atomic<bool> spawnSeen{false};
        std::atomic<bool> release{false};
        std::atomic<bool> killSeen{false};
        QThread* fake = QThread::create([&] {
            pollfd p{lfd, POLLIN, 0};
            if (::poll(&p, 1, 5000) <= 0) return;
            const int c = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
            if (c < 0) return;
            cortlandd::Frame f;
            if (!cortlandd::readFrameExactFd(c, f, 3000) || f.type != cortlandd::FrameType::Hello) {
                ::close(c);
                return;
            }
            const QByteArray ack =
                cortlandd::encodeHelloAck(cortlandd::kProtocolVersion, true, {}, cortlandd::buildId());
            cortlandd::writeAllFd(c, ack.constData(), ack.size(), 3000);
            if (!cortlandd::readFrameExactFd(c, f, 3000) || f.type != cortlandd::FrameType::Spawn) {
                ::close(c);
                return;
            }
            spawnSeen = true;
            QElapsedTimer t;
            t.start();
            while (!release && t.elapsed() < 5000) QThread::msleep(5);
            const QByteArray spawned = cortlandd::encodeJsonFrame(
                cortlandd::FrameType::Spawned,
                {{QStringLiteral("ok"), true}, {QStringLiteral("sessionId"), QStringLiteral("fake-s1")},
                 {QStringLiteral("pid"), 4242}});
            cortlandd::writeAllFd(c, spawned.constData(), spawned.size(), 3000);
            if (cortlandd::readFrameExactFd(c, f, 3000) && f.type == cortlandd::FrameType::Kill) {
                killSeen = true;
                const QByteArray ok = cortlandd::encodeFrame(cortlandd::FrameType::Ack);
                cortlandd::writeAllFd(c, ok.constData(), ok.size(), 1000);
            }
            ::close(c);
        });
        fake->start();
        auto joinFake = qScopeGuard([&] {
            release = true;
            fake->wait(10000);
            delete fake;
        });

        DaemonPty pane;
        pane.startAsync(QStringLiteral("/bin/sh"), {}, dir.path(), {}, 80, 24, 0, 0);
        QTRY_VERIFY_WITH_TIMEOUT(spawnSeen.load(), 5000);
        pane.closeSession();
        release = true;
        QVERIFY(fake->wait(10000));
        QVERIFY2(killSeen.load(), "closing a spawning pane left its session running");
    }

    // 2c. Task files reloaded from disk: an id that isn't a task id is never
    //     loaded, nor is a task whose sandboxed lead names an unsandboxed
    //     worker. An unsandboxed lead with a sandboxed worker (the delegate
    //     setup) still reloads.
    void reloadSkipsForgedAndSandboxEscalatingTasks() {
        QTemporaryDir dir(QStringLiteral("/tmp/cd-reload-forged-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString sock = dir.filePath(QStringLiteral("cortlandd.sock"));
        const QString ctrlSock = dir.filePath(QStringLiteral("cortland.sock"));
        TestDaemon server(sock, 30000, cortlandd::kDefaultExitedRetentionMs, cortlandd::kMaxRetainedExitedSessions,
                          ctrlSock);
        QVERIFY(server.listen());
        DaemonPty::setSocketPathOverride(sock);

        const QString plainA = QStringLiteral("88888888-8888-4888-8888-888888888001");
        const QString plainB = QStringLiteral("88888888-8888-4888-8888-888888888002");
        const QString boxed = QStringLiteral("88888888-8888-4888-8888-888888888003");
        auto spawn = [&](DaemonPty& pty, const QString& paneId, bool sandboxed) {
            pty.setSpawnMetadata(QJsonObject{{QStringLiteral("paneId"), paneId},
                                             {QStringLiteral("cwd"), dir.path()},
                                             {QStringLiteral("sandbox"), sandboxed}});
            return pty.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 15")},
                             dir.path(), {}, 80, 24, 0, 0);
        };
        DaemonPty a, b, c;
        QVERIFY(spawn(a, plainA, false));
        QVERIFY(spawn(b, plainB, false));
        QVERIFY(spawn(c, boxed, true));

        const QString folder = taskboard::tasksDir({}, dir.path());
        auto writeTask = [&](const QString& id, const QString& file, const QString& lead, const QString& worker) {
            taskboard::Task t;
            t.id = id;
            t.title = id;
            t.request = QStringLiteral("r");
            t.leadPane = lead;
            t.file = QDir(folder).filePath(file);
            t.created = QDateTime::currentDateTimeUtc();
            t.workers << taskboard::Worker{id + QStringLiteral(".1"), worker, QStringLiteral("impl"), QStringLiteral("p"),
                                           QStringLiteral("d"), QStringLiteral("worker"), QStringLiteral("working")};
            t.nextWorker = 2;
            QString err;
            QVERIFY2(taskboard::createNew(t.file, taskboard::render(t), &err), qPrintable(err));
        };
        writeTask(QStringLiteral("tokay"), QStringLiteral("tokay.md"), plainA, plainB);        // control
        writeTask(QStringLiteral("tmixa"), QStringLiteral("tmixa.md"), boxed, plainA);         // sandboxed lead: skipped
        writeTask(QStringLiteral("tmixb"), QStringLiteral("tmixb.md"), plainB, boxed);         // sandboxed worker: reloads
        writeTask(QStringLiteral("../evil"), QStringLiteral("tbad1.md"), plainA, plainB);      // forged id
        if (QTest::currentTestFailed()) return;

        // Any spawn reloads open tasks from the live sessions' directories.
        DaemonPty trigger;
        QVERIFY(spawn(trigger, QStringLiteral("88888888-8888-4888-8888-888888888004"), false));

        auto status = [&](const QString& id) {
            QJsonObject resp;
            QThread* caller = QThread::create([&] {
                resp = sendIpcSync(ctrlSock, {{QStringLiteral("action"), QStringLiteral("task_status")},
                                              {QStringLiteral("task"), id}});
            });
            caller->start();
            while (!caller->isFinished()) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            caller->wait();
            delete caller;
            return resp.value(QStringLiteral("ok")).toBool();
        };
        QVERIFY(status(QStringLiteral("tokay")));
        QVERIFY(!status(QStringLiteral("tmixa")));
        QVERIFY(status(QStringLiteral("tmixb")));
        QVERIFY(!status(QStringLiteral("../evil")));

        for (DaemonPty* p : {&a, &b, &c, &trigger}) p->closeSession();
    }

    // 6. Every remote script reaches ssh as one line, `sh -c '…'`, so it runs
    //    under sh whatever the login shell is (csh refuses a newline inside
    //    quotes; fish reads its own syntax), and probe, install, update with
    //    takeover, and uninstall still work through it.
    void remoteScriptsRunUnderShCForAnyLoginShell() {
        const QString daemonBin = findBuiltCortlanddBin();
        QVERIFY2(!daemonBin.isEmpty(), "built cortlandd binary not found");
        QTemporaryDir dir(QStringLiteral("/tmp/cd-shc-XXXXXX"));
        QVERIFY(dir.isValid());
        const QString fakeHome = dir.filePath(QStringLiteral("home"));
        const QString fakeRuntime = dir.filePath(QStringLiteral("run"));
        const QString bundleDir = dir.filePath(QStringLiteral("bundle"));
        QVERIFY(QDir().mkpath(fakeHome));
        QVERIFY(QDir().mkpath(fakeRuntime));
        QVERIFY(createTestBundle(bundleDir, daemonBin, hostUnameArch(), QStringLiteral("0.1.0"),
                                 QStringLiteral("0.1.0-shc-test"), nullptr, nullptr));

        QStringList commands;
        auto baseSsh = makeFakeSsh(fakeHome, fakeRuntime);
        RemoteInstaller installer;
        installer.setSshExec([&](const QString& h, const QString& cmd, const QByteArray& in, int t) {
            commands << cmd;
            // Like csh as the login shell: a newline in the command is fatal.
            if (cmd.contains(QLatin1Char('\n'))) {
                RemoteInstaller::SshExecResult r;
                r.started = true;
                r.exitCode = 1;
                r.error = QStringLiteral("Unmatched '.");
                return r;
            }
            return baseSsh(h, cmd, in, t);
        });
        installer.setBundleDirOverride(bundleDir);
        installer.setAuditLogPathOverride(dir.filePath(QStringLiteral("audit.log")));
        installer.setLocalBuildIdOverride(QStringLiteral("0.1.0-shc-test"));
        RemoteHostSpec spec;
        spec.name = QStringLiteral("simhost");
        spec.transport = QStringLiteral("ssh");
        spec.host = QStringLiteral("simhost");

        const auto pr = installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-shc-test"));
        QCOMPARE(pr.status, RemoteInstaller::ProbeStatus::NeedsInstall);
        const auto inst = installer.installOrUpdate(spec, pr.tarball, /*isUpdate=*/false);
        QVERIFY2(inst.ok, qPrintable(inst.error));
        QVERIFY(QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote/0.1.0/cortlandd")));
        const auto again = installer.probe(spec, QStringLiteral("0.1.0"), QStringLiteral("0.1.0-shc-test"));
        QVERIFY2(again.status != RemoteInstaller::ProbeStatus::Error, qPrintable(again.error));
        const auto uninst = installer.uninstall(spec, /*forceStopSessions=*/true);
        QVERIFY2(uninst.ok, qPrintable(uninst.error));
        QVERIFY(!QFileInfo::exists(fakeHome + QStringLiteral("/.local/share/cortland/remote")));

        QVERIFY(commands.size() >= 4);
        static const QRegularExpression wrapped(
            QStringLiteral("^sh -c 'eval \"\\$\\(printf %s ([A-Za-z0-9+/=]+) \\| base64 -d\\)\"'$"));
        for (const QString& cmd : commands) {
            const QRegularExpressionMatch m = wrapped.match(cmd);
            QVERIFY2(m.hasMatch(), qPrintable(cmd.left(200)));
            const QByteArray script = QByteArray::fromBase64(m.captured(1).toLatin1());
            QVERIFY2(script.contains('\n'), script.left(200).constData());  // multi-line scripts, one-line command
        }
    }
};

QTEST_GUILESS_MAIN(DaemonTests)
#include "daemon_tests.moc"
