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
    signal openFile(string path)
    signal showChanges(string root, string sourceKind, string defaultBranch, string path)

    readonly property var titles: ({ agents: qsTr("Agents"), git: qsTr("Git"), worktrees: qsTr("Worktrees") })

    Rectangle {
        id: header
        width: parent.width
        height: 32
        color: appTheme.crust
        Text {
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            text: (sidebar.titles[sidebar.panel] || "").toLocaleUpperCase(Qt.locale())
            color: appTheme.foreground
            font.pixelSize: 11
            font.weight: Font.DemiBold
        }
    }

    StackLayout {
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        currentIndex: sidebar.panel === "git" ? 1 : sidebar.panel === "worktrees" ? 2 : 0

        AgentsPanel {
            onActivated: (paneId) => sidebar.activated(paneId)
        }
        GitPanel {
            directory: sidebar.directory
            shown: sidebar.shown && sidebar.panel === "git"
            onOpenFile: (path) => sidebar.openFile(path)
            onShowChanges: (root, sourceKind, defaultBranch, path) =>
                sidebar.showChanges(root, sourceKind, defaultBranch, path)
        }
        WorktreesPanel {
            directory: sidebar.directory
        }
    }
}
