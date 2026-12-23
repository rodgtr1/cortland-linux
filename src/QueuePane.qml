import QtQuick

// The queue full width, as a pane (docs/queue.md, phase 3): the tracks view
// for one repository, opened from the sidebar's queue or the palette. Like a
// changes pane it isn't restored with the session.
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
    readonly property string workingDirectory: queue.model.root || root
    readonly property string branch: ""
    readonly property bool inWorktree: false
    readonly property string paneTitle: queue.model.repoName ? qsTr("Queue panel · %1").arg(queue.model.repoName) : qsTr("Queue panel")
    function hasRunningProcess() { return false }
    function foregroundProcess() { return "" }
    function openFind() {}
    // The view (scripts and screenshots reach it here).
    readonly property alias view: queue

    signal openFile(string path)
    signal goToPane(string paneId)
    signal openWorkers(string title, var paneIds, var done)
    signal openDiff(string worktree, string base)
    signal openAgent(string directory, var argv, string title)
    signal closeRequested()

    QueueView {
        id: queue
        anchors.fill: parent
        directory: pane.root
        shown: pane.visible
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
