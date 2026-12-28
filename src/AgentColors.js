.pragma library

// The color of an agent's state (agentinbox.h's bucketName), as the Agents
// panel's rows and the queue's Lead line show it.
function bucket(theme, name) {
    if (name === "asking") return theme.success
    if (name === "approval") return theme.palette(4)
    if (name === "failed") return theme.error
    if (name === "done") return theme.accent
    if (name === "working") return theme.warning
    return theme.overlay0
}
