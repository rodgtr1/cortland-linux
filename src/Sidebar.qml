import QtQuick
import QtQuick.Layouts
import QtQuick.Window

// The sidebar beside the icon rail: a 32px header with the panel's name in
// capitals, and the panel below it.
Rectangle {
    id: sidebar
    color: appTheme.mantle
    property string panel: "agents"
    property string directory: ""
    // Whether the sidebar is on screen, so a hidden Git or Files panel stops
    // refreshing: not while the window is minimized or hidden either. (The
    // Mac also checks occlusion; Wayland doesn't tell a window that.)
    property bool shown: visible && Window.window !== null && Window.visibility !== Window.Minimized
                         && Window.visibility !== Window.Hidden
    signal activated(string paneId)
    // `term`: a search result's query, highlighted in the built-in editor.
    signal openFile(string path, int line, string term)
    signal openTerminal(string directory)
    signal connectHost(string command, string title)
    signal showChanges(string root, string sourceKind, string defaultBranch, string path)

    readonly property var titles: ({ files: qsTr("Files"), agents: qsTr("Agents"), search: qsTr("Search"),
                                     git: qsTr("Git"), worktrees: qsTr("Worktrees"), hosts: qsTr("Hosts") })
    readonly property var order: ["agents", "git", "worktrees", "files", "search", "hosts"]

    // Puts the cursor in the search field, or the tree, once its panel shows.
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
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            text: (sidebar.titles[sidebar.panel] || "").toLocaleUpperCase(Qt.locale())
            color: appTheme.foreground
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }
    }

    StackLayout {
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        currentIndex: Math.max(0, sidebar.order.indexOf(sidebar.panel))

        AgentsPanel {
            id: agentsPanel
            onActivated: (paneId) => sidebar.activated(paneId)
        }
        GitPanel {
            directory: (!remoteHelper.isRemote || remoteHelper.fsSupported) ? sidebar.directory : ""
            shown: (!remoteHelper.isRemote || remoteHelper.fsSupported) && sidebar.shown && sidebar.panel === "git"
            onOpenFile: (path) => sidebar.openFile(path, 0, "")
            onShowChanges: (root, sourceKind, defaultBranch, path) =>
                sidebar.showChanges(root, sourceKind, defaultBranch, path)
        }
        WorktreesPanel {
            directory: (!remoteHelper.isRemote || remoteHelper.fsSupported) ? sidebar.directory : ""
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
        HostsPanel {
            shown: sidebar.shown && sidebar.panel === "hosts"
            onConnect: (command, title) => sidebar.connectHost(command, title)
        }
    }

    Rectangle {
        visible: remoteHelper.isRemote && !remoteHelper.fsSupported
                 && (sidebar.panel === "git" || sidebar.panel === "worktrees"
                     || sidebar.panel === "files" || sidebar.panel === "search")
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
