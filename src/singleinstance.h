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

} // namespace singleinstance
