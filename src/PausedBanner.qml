import QtQuick
import QtQuick.Controls

// The banner of a paused window, whose sessions another window took: take
// them back, or close this one. On its own so the tests can click it
// without the whole of Main.qml.
Rectangle {
    id: banner
    // Main.qml's window: closed through its close check.
    property var window: null
    width: Math.min(displacedBannerRow.implicitWidth + 28, banner.window.width - 32)
    height: displacedBannerRow.implicitHeight + 16
    radius: Math.min(8, appTheme.radius)
    color: appTheme.mantle
    border.color: appTheme.warning
    Row {
        id: displacedBannerRow
        anchors.centerIn: parent
        spacing: 10
        Label {
            text: qsTr("Sessions moved to %1. This window is paused; keystrokes are ignored.")
                      .arg(daemonControl.displacedByLabel)
            color: appTheme.foreground
            font.pixelSize: 12
            wrapMode: Text.WordWrap
            width: Math.min(implicitWidth, banner.window.width - 280)
            anchors.verticalCenter: parent.verticalCenter
        }
        Rectangle {
            width: takeBackBtnLabel.implicitWidth + 16
            height: 24
            radius: 4
            color: appTheme.accent
            opacity: daemonControl.takeoverBusy ? 0.6 : 1.0
            anchors.verticalCenter: parent.verticalCenter
            Text {
                id: takeBackBtnLabel
                anchors.centerIn: parent
                text: daemonControl.takeoverBusy ? qsTr("Taking back...") : qsTr("Take back here")
                color: appTheme.accentForeground
                font.pixelSize: 11
                font.weight: Font.DemiBold
            }
            HoverHandler { cursorShape: Qt.PointingHandCursor }
            TapHandler {
                enabled: !daemonControl.takeoverBusy
                onTapped: daemonControl.requestTakeover()
            }
        }
        Rectangle {
            objectName: "pausedCloseButton"
            width: closeDisplacedBtnLabel.implicitWidth + 16
            height: 24
            radius: 4
            color: appTheme.surface0
            border.color: appTheme.surface1
            anchors.verticalCenter: parent.verticalCenter
            Text {
                id: closeDisplacedBtnLabel
                anchors.centerIn: parent
                text: qsTr("Close window")
                color: appTheme.foreground
                font.pixelSize: 11
                font.weight: Font.DemiBold
            }
            HoverHandler { cursorShape: Qt.PointingHandCursor }
            // Through the window's close check: unsaved edits are asked about.
            TapHandler { onTapped: banner.window.close() }
        }
    }
}
