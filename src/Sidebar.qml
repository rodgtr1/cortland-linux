import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window

// The sidebar beside the icon rail: a 32px header with the panel's name in
// capitals (the queue's has a second row, its This repo | All switch), and the
// panel below it.
Rectangle {
    id: sidebar
    color: appTheme.mantle
    property string panel: "agents"
    property string directory: ""
    // The focused pane, which the Changes panel's selection follows.
    property string paneId: ""
    // Whether the sidebar is on screen, so a hidden Changes or Files panel stops
    // refreshing: not while the window is minimized or hidden either. (The
    // Mac also checks occlusion; Wayland doesn't tell a window that.)
    property bool shown: visible && Window.window !== null && Window.visibility !== Window.Minimized
                         && Window.visibility !== Window.Hidden
    signal activated(string paneId)
    // `term`: a search result's query, highlighted in the built-in editor.
    signal openFile(string path, int line, string term)
    signal openTerminal(string directory)
    signal showChanges(string root, string sourceKind, string defaultBranch, string path)
    // `repo`: a repository opened from the All list, shown there too.
    signal openQueue(string root, string repo)
    signal queueOpenWorkers(string title, var paneIds, var done)
    signal queueOpenDiff(string worktree, string base)
    signal queueOpenAgent(string directory, var argv, string title)

    readonly property var titles: ({ files: qsTr("Files"), agents: qsTr("Agents"), search: qsTr("Search"),
                                     changes: qsTr("Changes"), queue: qsTr("Queue") })
    readonly property var order: ["agents", "changes", "files", "search", "queue"]

    readonly property alias queuePanel: queuePanel
    readonly property alias queueView: queuePanel.here
    // The rail's Queue badge: what needs you in the focused pane's
    // repository, or with All on in every one, kept live while another panel
    // (or none) shows.
    readonly property int queueAttention: queuePanel.attention
    // Palette "Queue: Add item": a new spec for the focused pane's repository.
    function addQueueItem() { queuePanel.addItem() }

    // Puts the cursor in the search field, or the tree, once its panel shows.
    // The proof card's Merge it (ChangesPanel.askMerge).
    function askMerge(path) { changesPanel.askMerge(path) }
    function focusPanel() {
        if (panel === "search") searchPanel.focusField()
        else if (panel === "files") filesPanel.focusTree()
        else if (panel === "agents") agentsPanel.focusInbox()
    }

    Rectangle {
        id: header
        width: parent.width
        height: Math.round(32 * config.sidebarTextScale)
        color: appTheme.crust
        Text {
            id: headerTitle
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            text: (sidebar.titles[sidebar.panel] || "").toLocaleUpperCase(Qt.locale())
            color: appTheme.foreground
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }

        // The Changes panel's repository, New worktree and Refresh.
        Text {
            visible: changesTools.visible
            anchors.left: headerTitle.right
            anchors.leftMargin: 8
            anchors.right: changesTools.left
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            elide: Text.ElideMiddle
            text: (changesPanel.mainRow ? changesPanel.mainRow.path : changesPanel.root).split("/").pop()
            color: appTheme.overlay0
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
        }
        component HeaderIcon: Item {
            id: headerIcon
            property alias svg: glyph.svg
            property string tip
            property bool spinning: false
            property bool on: false
            signal clicked()
            width: 26
            height: parent.height
            VectorIcon {
                id: glyph
                anchors.centerIn: parent
                width: 16
                height: 16
                color: iconHover.hovered || headerIcon.on ? appTheme.foreground : appTheme.overlay0
                strokeWidth: 2
                RotationAnimation on rotation {
                    running: headerIcon.spinning
                    from: 0; to: 360; duration: 900; loops: Animation.Infinite
                    onRunningChanged: if (!running) glyph.rotation = 0
                }
            }
            HoverHandler { id: iconHover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: headerIcon.clicked() }
            ToolTip.visible: iconHover.hovered
            ToolTip.delay: 600
            ToolTip.text: tip
        }
        // The queue's repository (or in the All list how many things need you)
        // and the way to the full-width view. This repo | All is below, in
        // scopeRow.
        Text {
            objectName: "sidebarQueueRepo"
            readonly property bool list: queuePanel.all && !queuePanel.repo
            visible: sidebar.panel === "queue" && text.length > 0 && width > 16
            anchors.left: headerTitle.right
            anchors.leftMargin: 8
            anchors.right: queueTools.visible ? queueTools.left : parent.right
            anchors.rightMargin: queueTools.visible ? 2 : 6
            anchors.verticalCenter: parent.verticalCenter
            horizontalAlignment: list ? Text.AlignRight : Text.AlignLeft
            elide: list ? Text.ElideRight : Text.ElideMiddle
            text: list ? queuePanel.needsText : queuePanel.repoLabel
            color: list ? queuePanel.here.cNeeds : appTheme.subtext0
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            HoverHandler { id: queueRepoHover }
            ToolTip.visible: queueRepoHover.hovered && truncated
            ToolTip.delay: 600
            ToolTip.text: list ? text : queuePanel.repoLabel
        }
        Row {
            id: queueTools
            visible: sidebar.panel === "queue" && (queuePanel.all || queuePanel.here.model.root.length > 0)
            anchors.right: parent.right
            anchors.rightMargin: 6
            height: parent.height
            HeaderIcon {
                objectName: "sidebarQueueExpand"
                svg: '<path d="M14 4h6v6M10 20H4v-6M20 4l-7 7M4 20l7-7"/>'
                tip: qsTr("Open the queue full width")
                onClicked: sidebar.openQueue(queuePanel.all ? sidebar.directory : queuePanel.here.model.root || sidebar.directory,
                                             queuePanel.repo)
            }
        }
        Row {
            id: changesTools
            visible: sidebar.panel === "changes" && changesPanel.hasRepository && !remoteNotice.visible
            anchors.right: parent.right
            anchors.rightMargin: 6
            height: parent.height
            HeaderIcon {
                svg: '<path d="M12 5v14"/><path d="M5 12h14"/>'
                tip: qsTr("New worktree")
                on: changesPanel.formOpen
                onClicked: changesPanel.toggleForm()
            }
            HeaderIcon {
                svg: '<path d="M20 11a8 8 0 1 0-2.3 5.7"/><path d="M20 4v7h-7"/>'
                tip: qsTr("Refresh")
                spinning: gitModel.loading
                onClicked: changesPanel.refresh()
            }
        }
    }

    // The queue's switch, right under the title row and one header with it: as
    // high in both modes, so switching moves nothing. No height without it.
    Rectangle {
        id: scopeRow
        visible: sidebar.panel === "queue" && queuePanel.hasScope
        anchors.top: header.bottom
        width: parent.width
        height: visible ? queueScope.height + Math.round(10 * config.sidebarTextScale) : 0
        color: header.color
        QueueScope {
            id: queueScope
            panel: queuePanel
            halves: true
            x: headerTitle.anchors.leftMargin
            width: parent.width - 2 * x
        }
    }

    StackLayout {
        anchors.top: scopeRow.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        currentIndex: Math.max(0, sidebar.order.indexOf(sidebar.panel))

        AgentsPanel {
            id: agentsPanel
            onActivated: (paneId) => sidebar.activated(paneId)
        }
        ChangesPanel {
            id: changesPanel
            paneId: sidebar.paneId
            directory: (!remoteHelper.isRemote || remoteHelper.fsSupported) ? sidebar.directory : ""
            shown: (!remoteHelper.isRemote || remoteHelper.fsSupported) && sidebar.shown && sidebar.panel === "changes"
            onOpenFile: (path) => sidebar.openFile(path, 0, "")
            onShowChanges: (root, sourceKind, defaultBranch, path) =>
                sidebar.showChanges(root, sourceKind, defaultBranch, path)
        }
        FilesPanel {
            id: filesPanel
            directory: (!remoteHelper.isRemote || remoteHelper.fsSupported) ? sidebar.directory : ""
            shown: (!remoteHelper.isRemote || remoteHelper.fsSupported) && sidebar.shown && sidebar.panel === "files"
            onOpenFile: (path) => sidebar.openFile(path, 0, "")
            onOpenTerminal: (directory) => sidebar.openTerminal(directory)
        }
        SearchPanel {
            id: searchPanel
            onOpenFile: (path, line, term) => sidebar.openFile(path, line, term)
        }
        // The queue (experimental, [queue] enabled), narrow.
        QueuePanel {
            id: queuePanel
            directory: !remoteHelper.isRemote ? sidebar.directory : ""
            paneId: !remoteHelper.isRemote ? sidebar.paneId : ""
            shown: config.queueEnabled && sidebar.shown && sidebar.panel === "queue"
            counting: config.queueEnabled && !remoteHelper.isRemote
            hasScope: !remoteHelper.isRemote
            onOpenFile: (path) => sidebar.openFile(path, 0, "")
            onGoToPane: (paneId) => sidebar.activated(paneId)
            onOpenWorkers: (title, paneIds, done) => sidebar.queueOpenWorkers(title, paneIds, done)
            onOpenDiff: (worktree, base) => sidebar.queueOpenDiff(worktree, base)
            onOpenAgent: (directory, argv, title) => sidebar.queueOpenAgent(directory, argv, title)
        }
    }

    Rectangle {
        id: remoteNotice
        visible: remoteHelper.isRemote && !remoteHelper.fsSupported
                 && (sidebar.panel === "changes" || sidebar.panel === "files" || sidebar.panel === "search")
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        color: appTheme.mantle
        Text {
            anchors.centerIn: parent
            width: parent.width - 28
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignHCenter
            text: qsTr("Update cortlandd on %1 to browse remote files and git.").arg(remoteHelper.hostName)
            color: appTheme.foreground
            opacity: 0.65
            font.pixelSize: Math.round(12 * config.sidebarTextScale)
        }
    }
}
