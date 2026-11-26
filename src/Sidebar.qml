import QtQuick
import QtQuick.Layouts

// The sidebar beside the icon rail: a 32px header with the panel's name in
// capitals, and the panel below it.
Rectangle {
    id: sidebar
    color: appTheme.mantle
    property string panel: "agents"
    property string directory: ""
    // Whether the sidebar itself is shown, so a hidden Git panel stops refreshing.
    property bool shown: visible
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
            onActivated: (paneId) => sidebar.activated(paneId)
        }
        GitPanel {
            directory: sidebar.directory
            shown: sidebar.shown && sidebar.panel === "git"
            onOpenFile: (path) => sidebar.openFile(path, 0, "")
            onShowChanges: (root, sourceKind, defaultBranch, path) =>
                sidebar.showChanges(root, sourceKind, defaultBranch, path)
        }
        WorktreesPanel {
            directory: sidebar.directory
        }
        FilesPanel {
            id: filesPanel
            directory: sidebar.directory
            shown: sidebar.shown && sidebar.panel === "files"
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
}
