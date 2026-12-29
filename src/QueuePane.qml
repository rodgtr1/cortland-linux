import QtQuick

// The queue full width, as a pane (docs/queue.md, phase 3): the queue panel
// with more room, opened from the sidebar's queue or the palette. This repo is
// the one it was opened for. Like a changes pane it isn't restored with the
// session.
FocusScope {
    id: pane

    property string paneId: ""
    property bool dimmed: false
    property string root: ""
    // What the grid and window read from a pane.
    readonly property bool isQueuePane: true
    readonly property bool isChangesPane: false
    readonly property bool isEditorPane: false
    readonly property bool isTerminal: false
    // In All it stays: what's opened from the list isn't where this pane is.
    readonly property string workingDirectory: queue.all ? root : queue.here.model.root || root
    readonly property string branch: ""
    readonly property bool inWorktree: false
    readonly property string paneTitle: queue.all && !queue.repo ? qsTr("Queue panel · All")
                                      : queue.repoLabel ? qsTr("Queue panel · %1").arg(queue.repoLabel) : qsTr("Queue panel")
    function hasRunningProcess() { return false }
    function foregroundProcess() { return "" }
    function openFind() {}
    // The view in use (scripts and screenshots reach it here).
    readonly property var view: queue.view
    readonly property alias panel: queue

    signal openFile(string path)
    signal goToPane(string paneId)
    signal openWorkers(string title, var paneIds, var done)
    signal openDiff(string worktree, string base)
    signal openAgent(string directory, var argv, string title)
    signal closeRequested()

    QueuePanel {
        id: queue
        anchors.fill: parent
        directory: pane.root
        shown: pane.visible
        hasScope: typeof remoteHelper === "undefined" || !remoteHelper.isRemote
        focus: true
        onOpenFile: (path) => pane.openFile(path)
        onGoToPane: (id) => pane.goToPane(id)
        onOpenWorkers: (title, paneIds, done) => pane.openWorkers(title, paneIds, done)
        onOpenDiff: (worktree, base) => pane.openDiff(worktree, base)
        onOpenAgent: (directory, argv, title) => pane.openAgent(directory, argv, title)
        // Its buttons, dots and drawer keep their press from the TapHandler below.
        onActivated: pane.forceActiveFocus()
    }
    Rectangle {
        anchors.fill: parent
        color: appTheme.background
        opacity: pane.dimmed ? 0.25 : 0
        Behavior on opacity { NumberAnimation { duration: 120 } }
    }
    // A click anywhere makes it the active pane.
    TapHandler { gesturePolicy: TapHandler.DragThreshold; onTapped: pane.forceActiveFocus() }
}
