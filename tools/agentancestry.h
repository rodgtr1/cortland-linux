#pragma once

// Whether the agent a hook runs for is itself run by another agent in the same
// pane (`agy -p` in a shell call of Claude's). Such an agent inherits the
// pane's id, but only the pane's outermost agent speaks for the pane: the
// helpers send no status and no telemetry for a nested one (docs/protocol.md
// §5.3).

#include <QByteArray>
#include <QList>
#include <functional>
#include <optional>
#include <sys/types.h>

namespace agentancestry {

struct Process {
    pid_t parent = 0;
    pid_t group = 0;
    QList<QByteArray> argv;
    // Its CORTLAND_PANE_ID, empty without one; unset when its environment
    // can't be read (Codex keeps its own private).
    std::optional<QByteArray> pane;
};

// A process from /proc, or unset when it can't be read.
std::optional<Process> readProcess(pid_t pid);

using Lookup = std::function<std::optional<Process>(pid_t)>;

// `hookParent` is the hook's parent process and `pane` the pane it reports to.
// False whenever it can't tell: the hook then reports as if it weren't nested.
bool isNested(pid_t hookParent, const QByteArray& pane, const Lookup& lookup = readProcess);

}  // namespace agentancestry
