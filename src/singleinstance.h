#pragma once

#include <QString>

// One Cortland per control socket. A second launch (the app launcher, or
// Super+Return with Cortland as the default terminal) would otherwise take
// over the socket, cutting the first window's panes off from their hooks,
// cortland-ctl and the bar widget. Instead it asks the running instance for
// a new tab (new_tab with `exec` and `raise`) and exits.
namespace singleinstance {

enum class Result {
    Forwarded,   // the running instance opened the tab
    Refused,     // it's running but said no (the tab limit); the error is on stderr
    NotRunning,  // nothing answered within the time limit: start as the instance
};
// Sends the new tab to an instance listening on `socketPath`. `cwd` and
// `command` may be empty.
Result forwardNewTab(const QString& socketPath, const QString& cwd, const QString& command, int timeoutMs = 3000);

// Exclusive per-socket GUI instance lock (flock on `<socketPath>.lock`),
// held for the lifetime of the sole Cortland window.
class InstanceLock {
public:
    InstanceLock() = default;
    ~InstanceLock();
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;
    InstanceLock(InstanceLock&& other) noexcept;
    InstanceLock& operator=(InstanceLock&& other) noexcept;

    static QString lockPathFor(const QString& controlSocketPath);
    bool tryAcquire(const QString& controlSocketPath);
    bool isLocked() const { return m_fd >= 0; }
    void release();

private:
    int m_fd = -1;
};

// Enforces one GUI window per control socket:
//  - If an instance is already serving, forwards a new tab (Result::Forwarded).
//  - Otherwise tries to acquire `lockOut` (flock). If acquired, returns
//    Result::NotRunning and the caller becomes the sole window.
//  - If another GUI holds the lock (still starting or temporarily busy),
//    retries forwardNewTab() for up to `retryTimeoutMs` (~10 s) and returns
//    Forwarded if it succeeds or Refused on timeout (never opens a second window).
Result acquireOrForward(const QString& socketPath, const QString& cwd, const QString& command, InstanceLock& lockOut,
                        int retryTimeoutMs = 10000);

} // namespace singleinstance
