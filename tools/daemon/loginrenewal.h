#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

namespace privatefiles {
class Lock;
}

// Keeps the sandboxes' copies of an agent's login as the person's own is, and
// has the person's own agent renew that one, outside any sandbox, as the copies
// can't be. CodexLogin and GrokLogin say how for theirs.
//
// Only the time decides when: the person's login is about to expire, or has,
// while a sandbox that uses the agent runs. Nothing a sandbox does or reports
// leads to a renewal, so none can ask for one. One runs at a time, whatever the
// number of workspaces or cortlandds, and one login is tried a few times only.
//
// The agent starts in an empty folder of Cortland's (so no project's settings,
// hooks or MCP servers are read), is asked for the renewal and nothing else,
// and is stopped after it. Only a login that expires later counts as renewed.
class LoginRenewal : public QObject {
    Q_OBJECT
public:
    struct Limits {
        qint64 aheadSeconds = 10 * 60;  // how long before it expires
        int attempts = 3;               // for one login
        qint64 pauseSeconds = 5 * 60;   // between any two; doubled after each failure
        // The agent may be halfway through storing the new login, so this is far
        // longer than it needs.
        int timeoutMs = 90 * 1000;
        int tickMs = 60 * 1000;
    };
    ~LoginRenewal() override;

    void setLimits(const Limits& limits);
    // Updates the copies, and renews the login if it's time.
    void check();
    bool renewing() const { return m_process != nullptr; }

signals:
    // Never holds anything of the login.
    void log(const QString& message);
    void renewed(bool ok);

protected:
    struct Agent {
        QString name;     // "Codex"
        QString program;  // "codex", which also names Cortland's files for it
        QString folder;   // "/.codex", from home; its login is auth.json in there
    };
    // `base` is panelaunch::sandboxAgentsBase. `needed`: a sandbox that uses the
    // agent is running. `environment`: what to look for it and run it with.
    LoginRenewal(const Agent& agent, const QString& base, const QString& home, std::function<bool()> needed,
                 std::function<QProcessEnvironment()> environment, QObject* parent);

    const QString& base() const { return m_base; }
    const QString& home() const { return m_home; }

    virtual void syncCopies() = 0;
    virtual QByteArray savedLogin() const = 0;
    virtual std::optional<qint64> expiryOf(const QByteArray& login) const = 0;
    virtual bool usable(const QByteArray& login) const = 0;    // one a sandbox gets a copy of
    virtual bool renewable(const QByteArray& login) const = 0;  // with something to renew it
    virtual QStringList arguments() const = 0;
    // `env` has nothing of Cortland's, and the person's HOME.
    virtual void prepareEnvironment(QProcessEnvironment& env) const = 0;
    virtual void aboutToStart(QProcess&) {}
    virtual void started(QProcess&) {}
    virtual void readReply(QProcess&) {}

private:
    void watch();
    void renewIfDue();
    void finished();
    void signalAll(int signal);

    const Agent m_agent;
    QString m_base;
    QString m_home;
    std::function<bool()> m_needed;
    std::function<QProcessEnvironment()> m_environment;
    Limits m_limits;
    // Children, so that they follow it to another thread.
    QFileSystemWatcher m_watcher{this};
    QTimer m_settle{this};
    QTimer m_tick{this};
    QTimer m_timeout{this};
    qint64 m_pid = 0;  // also its process group's
    std::unique_ptr<QProcess> m_process;
    std::unique_ptr<privatefiles::Lock> m_lock;
    qint64 m_expiredAt = 0;  // the login's expiry when the renewal began
};
