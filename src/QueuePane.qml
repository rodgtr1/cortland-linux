import QtQuick

// The queue full width, as a pane (docs/queue.md, "Every repository on one
// page"), opened from the sidebar's queue or the palette: every repository's,
// the one it was opened for first, or in a remote window that one's alone.
// Like a changes pane it isn't restored with the session.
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
    // Every repository's: not in a remote window, as the queues here are this machine's.
    readonly property bool everywhere: typeof remoteHelper === "undefined" || !remoteHelper.isRemote
    // Where it was opened for, whatever is open on it.
    readonly property string workingDirectory: (panel && panel.workingDirectory) || root
    readonly property string branch: ""
    readonly property bool inWorktree: false
    readonly property string paneTitle: !everywhere && view && view.model.repoName ? qsTr("Queue panel · %1").arg(view.model.repoName)
                                                                                  : qsTr("Queue panel")
    function hasRunningProcess() { return false }
    function foregroundProcess() { return "" }
    function openFind() {}
    // The view in use (scripts and screenshots reach it here).
    readonly property var view: panel ? panel.view : null
    readonly property var panel: loader.item

    signal openFile(string path)
    signal goToPane(string paneId)
    signal openWorkers(string title, var paneIds, var done)
    signal openDiff(string worktree, string base)
    signal openAgent(string directory, var argv, string title)
    signal closeRequested()

    Loader {
        id: loader
        anchors.fill: parent
        focus: true
        sourceComponent: pane.everywhere ? all : one
    }
    Component {
        id: all
        QueuePage {
            focus: true
            directory: pane.root
            shown: pane.visible
        }
    }
    Component {
        id: one
        QueuePanel {
            focus: true
            directory: pane.root
            shown: pane.visible
            hasScope: false
        }
    }
    Connections {
        target: loader.item
        function onOpenFile(path) { pane.openFile(path) }
        function onGoToPane(id) { pane.goToPane(id) }
        function onOpenWorkers(title, paneIds, done) { pane.openWorkers(title, paneIds, done) }
        function onOpenDiff(worktree, base) { pane.openDiff(worktree, base) }
        function onOpenAgent(directory, argv, title) { pane.openAgent(directory, argv, title) }
        // Its buttons, dots and drawer keep their press from the TapHandler below.
        function onActivated() { pane.forceActiveFocus() }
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
