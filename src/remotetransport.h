#pragma once

#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

class Config;

struct RemoteHostSpec {
    QString name;        // Display name / config alias
    QString transport;   // "ssh" (default) or "command"
    QString host;        // SSH host, user@host, or ~/.ssh/config alias
    QString remoteBin;   // Remote cortlandd binary (default "cortlandd")
    QStringList command; // Explicit argv when transport == "command"

    bool isValid() const {
        if (transport == QLatin1String("command")) return !command.isEmpty();
        return !host.isEmpty();
    }
};

// Transport-agnostic multiplexed byte-stream client for connecting a local
// Cortland window to a remote `cortlandd --bridge` process (over SSH in v1, or
// any custom transport command / future E2E-encrypted relay).
//
// Security: never binds a local TCP port or a local Unix socket file. Each
// virtual channel is exposed to DaemonPty / DaemonControlClient as an anonymous
// socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC) fd.
class RemoteTransport : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool connected READ isConnected NOTIFY connectedChanged)
    Q_PROPERTY(bool reconnecting READ isReconnecting NOTIFY connectedChanged)
    Q_PROPERTY(QString hostName READ hostName CONSTANT)
    Q_PROPERTY(QString lastError READ lastError NOTIFY errorChanged)
    Q_PROPERTY(QString notice READ notice NOTIFY noticeReceived)

public:
    explicit RemoteTransport(RemoteHostSpec spec, QObject* parent = nullptr);
    ~RemoteTransport() override;

    // Starts the transport child process and waits up to `timeoutMs` for the
    // initial Ping/Pong readiness check.
    bool start(int timeoutMs = 10000, QString* error = nullptr);
    void stop();

    // Opens a new virtual channel to the remote `cortlandd.sock` and returns
    // the client end of an anonymous AF_UNIX socketpair (caller owns the fd).
    // Safe to call from any thread.
    int openChannel(int timeoutMs = 5000, QString* error = nullptr, const std::atomic<bool>* cancel = nullptr);

    bool isConnected() const { return m_connected.load(std::memory_order_acquire); }
    bool isReconnecting() const { return m_reconnecting.load(std::memory_order_acquire); }
    QString hostName() const { return m_spec.name.isEmpty() ? m_spec.host : m_spec.name; }
    const RemoteHostSpec& spec() const { return m_spec; }
    QString lastError() const;
    QString notice() const;

    Q_INVOKABLE void reconnectNow();

    void setReconnectEnabled(bool on) { m_reconnectEnabled.store(on, std::memory_order_release); }
    void setPingTimingForTest(int intervalMs, int timeoutMs);
    void setBackoffInitialMsForTest(int ms) { m_backoffInitialMs.store(std::max(10, ms), std::memory_order_release); }
    pid_t transportPidForTest() const { return m_childPid.load(std::memory_order_acquire); }

    static bool isValidRemoteHost(const QString& target);
    static bool isValidRemoteBin(const QString& bin);
    static QStringList buildTransportCommand(const RemoteHostSpec& spec, QString* error = nullptr);
    static QList<RemoteHostSpec> parseConfiguredHosts(const QVariantList& list);
    static RemoteHostSpec resolveHost(const QString& target, const QVariantList& configuredHosts,
                                      const QString& homeDir = {});
    static QVariantList listAvailableHosts(const QVariantList& configuredHosts, const QString& homeDir = {});

signals:
    void connected();
    void disconnected(const QString& reason);
    void reconnecting(int attempt, int delayMs);
    void connectedChanged();
    void errorChanged();
    void noticeReceived(const QString& message);

private:
    struct PendingOpen {
        uint32_t channelId = 0;
        int peerFd = -1;  // sv[1], owned by transport thread once accepted
        bool done = false;
        bool ok = false;
        QString error;
        std::mutex mu;
        std::condition_variable cv;
    };

    struct Channel {
        uint32_t id = 0;
        int fd = -1;  // sv[1]
        QByteArray outbox;
        qsizetype outboxOffset = 0;
    };

    void runLoop();
    bool spawnChild(int& stdinFd, int& stdoutFd, int& stderrFd, pid_t& pid, QString& errOut);
    void reapChild(pid_t& pid, int& stdinFd, int& stdoutFd, int& stderrFd);
    void wakeIoThread();
    void notifyInitialConnect(bool ok, const QString& err);
    void failAllPendingOpens(const QString& err);
    void setLastError(const QString& err);

    RemoteHostSpec m_spec;
    QStringList m_argv;
    int m_wakePipe[2] = {-1, -1};
    std::thread m_thread;
    std::atomic<bool> m_stopping{false};
    std::atomic<bool> m_connected{false};
    std::atomic<bool> m_reconnecting{false};
    std::atomic<bool> m_reconnectEnabled{true};
    std::atomic<bool> m_reconnectNow{false};
    std::atomic<pid_t> m_childPid{-1};
    std::atomic<uint32_t> m_nextChannelId{1};
    std::atomic<int> m_pingIntervalMs{10000};
    std::atomic<int> m_pingTimeoutMs{15000};
    std::atomic<int> m_backoffInitialMs{1000};

    mutable std::mutex m_stateMu;
    QString m_lastError;
    QString m_notice;
    bool m_noticeEmitted = false;

    std::mutex m_initMu;
    std::condition_variable m_initCv;
    bool m_initDone = false;
    bool m_initOk = false;
    QString m_initError;

    std::mutex m_openMu;
    QList<std::shared_ptr<PendingOpen>> m_openQueue;
};

// QML-facing facade for remote window state, reconnect control, and launching
// remote windows from the Command Palette.
class RemoteHelper : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool isRemote READ isRemote CONSTANT)
    Q_PROPERTY(QString hostName READ hostName CONSTANT)
    Q_PROPERTY(bool connected READ isConnected NOTIFY stateChanged)
    Q_PROPERTY(bool reconnecting READ isReconnecting NOTIFY stateChanged)
    Q_PROPERTY(QString error READ error NOTIFY stateChanged)
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)

public:
    explicit RemoteHelper(RemoteTransport* transport, const Config* config, QObject* parent = nullptr);

    bool isRemote() const { return m_transport != nullptr; }
    QString hostName() const { return m_transport ? m_transport->hostName() : QString(); }
    bool isConnected() const { return m_transport ? m_transport->isConnected() : true; }
    bool isReconnecting() const { return m_transport ? m_transport->isReconnecting() : false; }
    QString error() const { return m_transport ? m_transport->lastError() : QString(); }
    QString notice() const { return m_transport ? m_transport->notice() : QString(); }

    Q_INVOKABLE void reconnectNow();
    Q_INVOKABLE QVariantList availableHosts() const;
    Q_INVOKABLE bool openRemoteWindow(const QString& target) const;

signals:
    void stateChanged();
    void noticeChanged(const QString& message);

private:
    RemoteTransport* m_transport = nullptr;
    const Config* m_config = nullptr;
};
