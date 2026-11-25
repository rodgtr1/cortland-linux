import QtQuick
import QtQuick.Layouts

// The sidebar beside the icon rail: a 32px header with the panel's name in
// capitals, and the panel below it.
Rectangle {
    id: sidebar
    color: appTheme.mantle
    property string panel: "agents"
    property string directory: ""
    signal activated(string paneId)

    readonly property var titles: ({ agents: qsTr("Agents"), worktrees: qsTr("Worktrees") })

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
        currentIndex: sidebar.panel === "worktrees" ? 1 : 0

        AgentsPanel {
            onActivated: (paneId) => sidebar.activated(paneId)
        }
        WorktreesPanel {
            directory: sidebar.directory
        }
    }
}
