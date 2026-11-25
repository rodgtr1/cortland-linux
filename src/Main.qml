import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import Cortland

ApplicationWindow {
    id: win
    width: 1100
    height: 700
    minimumWidth: 400
    minimumHeight: 240
    visible: true
    title: pane.title.length > 0 ? pane.title : "Cortland"
    color: theme.background

    Material.theme: theme.dark ? Material.Dark : Material.Light
    Material.accent: theme.accent
    Material.roundedScale: theme.radius

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true

        TerminalView {
            id: pane
            objectName: "pane"
            anchors.fill: parent
            focus: true
            theme: theme
            command: launch.command
            workingDirectory: launch.directory
            onFinished: if (!launch.scripted) Qt.quit()
            onLinkActivated: (url) => Qt.openUrlExternally(url)
        }
    }
}
