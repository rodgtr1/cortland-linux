import QtQuick

// Ctrl+Shift+Q: the Queue panel, as Ctrl+Shift+E/A/G are theirs (a new panel
// opens; the one already showing hides the sidebar). Only while the queue is
// on ([queue] enabled) and the window is local, as the rail's icon. On its
// own so the tests can press it without the whole window.
Shortcut {
    // Has togglePanel(id): Main.qml's window.
    property var target: null
    sequence: "Ctrl+Shift+Q"
    context: Qt.ApplicationShortcut
    enabled: config.queueEnabled && !remoteHelper.isRemote
    onActivated: if (target) target.togglePanel("queue")
}
