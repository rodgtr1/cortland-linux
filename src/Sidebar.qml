import QtQuick
import QtQuick.Layouts

// The sidebar: a row of panel names at the top and the chosen panel below.
Rectangle {
    id: sidebar
    color: appTheme.surface
    property string panel: "agents"
    property string directory: ""
    signal activated(string paneId)

    readonly property var panels: [
        { id: "agents", label: qsTr("Agents") },
        { id: "worktrees", label: qsTr("Worktrees") }
    ]

    Row {
        id: switcher
        x: 14
        y: 12
        spacing: 16
        Repeater {
            model: sidebar.panels
            delegate: Text {
                required property var modelData
                text: modelData.label
                color: appTheme.foreground
                opacity: sidebar.panel === modelData.id ? 1 : 0.5
                font.pixelSize: 13
                font.weight: sidebar.panel === modelData.id ? Font.DemiBold : Font.Normal
                // The count of edits waiting, on the Agents label.
                Rectangle {
                    visible: modelData.id === "agents" && approvals.count > 0
                    anchors.left: parent.right
                    anchors.leftMargin: 4
                    anchors.top: parent.top
                    width: 7
                    height: 7
                    radius: 3.5
                    color: appTheme.palette(3)
                }
                HoverHandler { cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: sidebar.panel = modelData.id }
            }
        }
    }

    StackLayout {
        anchors.top: switcher.bottom
        anchors.topMargin: 10
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        currentIndex: sidebar.panel === "worktrees" ? 1 : 0

        AgentsPanel {
            showHeading: false
            onActivated: (paneId) => sidebar.activated(paneId)
        }
        WorktreesPanel {
            directory: sidebar.directory
        }
    }
}
