import QtQuick
import Cortland

// The focused pane's queue (QueueView), in the sidebar, with a line at the
// bottom when other repositories need you (docs/queue.md, "Every repository on
// one page"). In a remote window, whose other queues this machine doesn't
// have, also the full-width pane, without the line.
FocusScope {
    id: panel

    // The focused pane and its folder.
    property string directory: ""
    property string paneId: ""
    property bool shown: true
    // Keeps `attention` (the rail's badge) live while not shown.
    property bool counting: false
    // False in a remote window: the queues here are this machine's.
    property bool hasScope: true

    readonly property alias here: here
    readonly property alias view: here
    readonly property alias overview: overview
    readonly property string workingDirectory: here.model.root || directory
    // What needs you in every repository; until that's known, in this one.
    readonly property int attention: overview.loaded ? overview.needsYou : here.model.attention
    // This one's root, kept while it can't be read, until the folder changes.
    property string root: ""
    onDirectoryChanged: root = ""
    // What needs you in the others: 0 until it's known which one this is.
    readonly property int elsewhere: {
        if (!hasScope || !overview.loaded || (!root && !here.model.error)) return 0
        const mine = overview.repos.find(r => root ? r.root === root : directory === r.root || directory.startsWith(r.root + "/"))
        return Math.max(0, overview.needsYou - (mine ? mine.needsYou : 0))
    }

    signal openFile(string path)
    signal goToPane(string paneId)
    signal openWorkers(string title, var paneIds, var done)
    signal openDiff(string worktree, string base)
    signal openAgent(string directory, var argv, string title)
    signal activated()
    // The full-width page.
    signal openPage()

    function openItem(root, id) { here.openFor(id) }
    // A new spec for the focused pane's repository, also while hidden.
    function addItem() { here.addItem(here.model.active ? "" : directory) }

    Keys.onEscapePressed: (event) => {
        if (here.drawerOpen || here.reviewOpen) here.closeDrawer()
        else event.accepted = false
    }

    QueueOverview {
        id: overview
        active: panel.hasScope && config.queueEnabled && ((panel.shown && panel.visible) || panel.counting)
        held: here.pressing
    }
    Connections {
        target: here.model
        function onChanged() { if (here.model.root) panel.root = here.model.root }
    }

    QueueView {
        id: here
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: others.top
        directory: panel.directory
        paneId: panel.paneId
        shown: panel.shown
        // Its own count is only for the badge until all of them are known.
        counting: panel.counting && !overview.loaded
        onOpenFile: (path) => panel.openFile(path)
        onGoToPane: (id) => panel.goToPane(id)
        onOpenWorkers: (title, paneIds, done) => panel.openWorkers(title, paneIds, done)
        onOpenDiff: (worktree, base) => panel.openDiff(worktree, base)
        onOpenAgent: (directory, argv, title) => panel.openAgent(directory, argv, title)
        onActivated: panel.activated()
    }

    Rectangle {
        id: others
        objectName: "queueOthers"
        visible: panel.elsewhere > 0
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: visible ? othersText.implicitHeight + 2 * here.px(9) : 0
        color: othersHover.hovered ? here.cLine : appTheme.crust
        Rectangle { width: parent.width; height: 1; color: here.cLine }
        Text {
            id: othersText
            objectName: "queueOthersText"
            x: here.px(12)
            y: here.px(9)
            width: parent.width - 2 * x
            text: panel.elsewhere === 1 ? qsTr("1 needs you in another repo") : qsTr("%1 need you in other repos").arg(panel.elsewhere)
            wrapMode: Text.WordWrap
            color: here.cNeeds
            font.pixelSize: here.px(12)
            font.weight: Font.Medium
        }
        Accessible.role: Accessible.Button
        Accessible.name: othersText.text
        Accessible.onPressAction: panel.openPage()
        HoverHandler { id: othersHover; cursorShape: Qt.PointingHandCursor }
        TapHandler { gesturePolicy: TapHandler.ReleaseWithinBounds; onTapped: panel.openPage() }
    }
}
