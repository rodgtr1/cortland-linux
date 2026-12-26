#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QTimer>

#include <functional>
#include <memory>

namespace privatefiles {
class Lock;
}

// Keeps the sandboxes' copies of Codex's login (codexsandbox::syncLogins) as
// the person's own is, and has the person's own Codex renew that one, outside
// any sandbox, as the copies can't be.
//
// Only the time decides when: the login in ~/.codex is about to expire, or has,
// while a sandbox that uses Codex runs. Nothing a sandbox does or reports leads
// to a renewal, so none can ask for one. One runs at a time, whatever the
// number of workspaces or cortlandds, and one login is tried a few times only.
//
// Codex starts in an empty folder of Cortland's (so no project's settings,
// hooks or MCP servers are read), is asked for the renewal and nothing else,
// and is stopped after it.
class CodexLogin : public QObject {
    Q_OBJECT
public:
    struct Limits {
        qint64 aheadSeconds = 10 * 60;  // how long before it expires
        int attempts = 3;               // for one login
        qint64 pauseSeconds = 5 * 60;   // between any two; doubled after each failure
        // Codex may be halfway through storing the new login, so this is far
        // longer than it needs.
        int timeoutMs = 90 * 1000;
        int tickMs = 60 * 1000;
    };
    // `base` is panelaunch::sandboxAgentsBase. `needed`: a sandbox that uses
    // Codex is running. `environment`: what to look for Codex and run it with.
    CodexLogin(const QString& base, const QString& home, std::function<bool()> needed,
               std::function<QProcessEnvironment()> environment, QObject* parent = nullptr);
    ~CodexLogin() override;

    void setLimits(const Limits& limits);
    // Updates the copies, and renews the login if it's time.
    void check();
    bool renewing() const { return m_codex != nullptr; }

signals:
    // Never holds anything of the login.
    void log(const QString& message);
    void renewed(bool ok);

private:
    void watch();
    void renewIfDue();
    void readReply();
    void finished();
    void signalAll(int signal);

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
    std::unique_ptr<QProcess> m_codex;
    std::unique_ptr<privatefiles::Lock> m_lock;
    qint64 m_expiredAt = 0;  // the login's expiry when the renewal began
};
