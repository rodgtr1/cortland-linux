#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <cerrno>
#include <csignal>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "agentstate.h"
#include "approvals.h"
#include "config.h"
#include "daemoncontrolclient.h"
#include "daemonprotocol.h"
#include "daemonpty.h"
#include "daemonserver.h"
#include "ipcserver.h"
#include "sandbox.h"
#include "sessionstore.h"
#include "singleinstance.h"

namespace {

bool processAlive(pid_t pid) {
    if (pid <= 0) return false;
    return ::kill(pid, 0) == 0 || errno == EPERM;
}

// Runs DaemonServer on its own QThread so synchronous client handshakes on the
// test thread never deadlock against the server's QSocketNotifier event loop.
struct TestDaemon {
    QThread thread;
    cortlandd::DaemonServer* server = nullptr;

    explicit TestDaemon(const QString& sock, int idleMs = 30000,
                        int exitedRetentionMs = cortlandd::kDefaultExitedRetentionMs,
                        int maxRetainedExited = cortlandd::kMaxRetainedExitedSessions,
                        const QString& controlSock = {}, const QString& configPath = {}) {
        server = new cortlandd::DaemonServer(sock, idleMs, cortlandd::kDefaultReplayCapacity,
                                             exitedRetentionMs, maxRetainedExited, nullptr, controlSock, configPath);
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
};

} // namespace

class DaemonTests : public QObject {
    Q_OBJECT

private slots:
    void init() {
        DaemonPty::resetTakeoverStateForTest();
        DaemonPty::setAutoStartEnabled(false);
        DaemonPty::setSocketPathOverride({});
        DaemonPty::setControlSocketPathOverride({});
    }

    void cleanup() {
        DaemonPty::resetTakeoverStateForTest();
        DaemonPty::setSocketPathOverride({});
        DaemonPty::setControlSocketPathOverride({});
        DaemonPty::setAutoStartEnabled(true);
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

    void quitPromptTextFormatting() {
        QCOMPARE(SessionStore::quitPromptText(1, {}, true, {}),
                 QStringLiteral("1 agent will keep running in the background. Quit Cortland?"));
        QCOMPARE(SessionStore::quitPromptText(3, {}, true, {}),
                 QStringLiteral("3 agents will keep running in the background. Quit Cortland?"));
        QCOMPARE(SessionStore::quitPromptText(1, {}, false, {}),
                 QStringLiteral("1 agent will be stopped. Quit Cortland?"));
        QCOMPARE(SessionStore::quitPromptText(2, {}, false, {}),
                 QStringLiteral("2 agents will be stopped. Quit Cortland?"));
        QCOMPARE(SessionStore::quitPromptText(0, {QStringLiteral("vim")}, true, {}),
                 QStringLiteral("Quit Cortland? It is still running vim."));
        const QString mixed = SessionStore::quitPromptText(1, {}, true, {QStringLiteral("notes.md")});
        QVERIFY(mixed.contains(QStringLiteral("1 agent will keep running in the background.")));
        QVERIFY(mixed.contains(QStringLiteral("Unsaved changes to notes.md will be lost.")));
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

        // 1. With a window attached: non-UUID targets (including task worker ids
        //    like "t7q4a.1" known only to Automation) are forwarded to the window.
        DaemonControlClient winClient;
        QStringList forwardedTargets;
        connect(&winClient, &DaemonControlClient::forwardRequest, this,
                [&](int reqId, bool, qint64, const QString&, const QJsonObject& req) {
                    forwardedTargets << (req.value(QStringLiteral("action")).toString() + QLatin1Char(':') +
                                         req.value(QStringLiteral("pane_id")).toString());
                    winClient.sendForwardResponse(
                        reqId, {{QStringLiteral("ok"), true},
                                {QStringLiteral("result"), QJsonObject{{QStringLiteral("matched"), true}}}});
                });
        QVERIFY2(winClient.attach(sock, ctrlSock, false, 1500), qPrintable(winClient.lastError()));

        const QJsonObject fwdWait = callCtrl({{QStringLiteral("action"), QStringLiteral("wait_agent_status")},
                                              {QStringLiteral("pane_id"), QStringLiteral("t7q4a.1")},
                                              {QStringLiteral("status"), QStringLiteral("working")},
                                              {QStringLiteral("timeout_ms"), 500}});
        QVERIFY2(fwdWait.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QString::fromUtf8(QJsonDocument(fwdWait).toJson(QJsonDocument::Compact))));
        QCOMPARE(fwdWait.value(QStringLiteral("result")).toObject().value(QStringLiteral("matched")).toBool(), true);

        const QJsonObject fwdSend = callCtrl({{QStringLiteral("action"), QStringLiteral("pane_send_text")},
                                              {QStringLiteral("pane_id"), QStringLiteral("worker-alpha")},
                                              {QStringLiteral("text"), QStringLiteral("hi")}});
        QVERIFY(fwdSend.value(QStringLiteral("ok")).toBool());
        QCOMPARE(forwardedTargets,
                 (QStringList{QStringLiteral("wait_agent_status:t7q4a.1"), QStringLiteral("pane_send_text:worker-alpha")}));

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
};

QTEST_GUILESS_MAIN(DaemonTests)
#include "daemon_tests.moc"
