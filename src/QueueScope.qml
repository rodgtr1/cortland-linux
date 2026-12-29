import QtQuick
import QtQuick.Controls

// "This repo | All" in the queue panel's header (docs/queue.md, "This repo and
// All"): the focused pane's queue, or every repository with open work. With
// one repository of the list opened All stays lit, and goes back to the list;
// This repo goes to the focused pane's.
Rectangle {
    id: scope
    objectName: "queueScope"
    // The QueuePanel it switches.
    property var panel: null
    // In the sidebar: two equal halves of the width it's given, on one track.
    // Else beside the title, as wide as its labels.
    property bool halves: false
    property real textScale: config.sidebarTextScale
    function px(n) { return Math.round(n * textScale) }
    implicitWidth: sides.implicitWidth
    implicitHeight: px(halves ? 24 : 20)
    radius: px(5)
    color: halves ? appTheme.background : "transparent"

    component Side: Item {
        id: side
        property string text
        property string tip
        property bool on: false
        signal tapped()
        width: scope.halves ? scope.width / 2 : label.implicitWidth + 2 * scope.px(5)
        height: scope.height
        Accessible.role: Accessible.RadioButton
        Accessible.name: text
        Accessible.checked: on
        Accessible.onPressAction: tapped()
        Rectangle {
            anchors.fill: parent
            radius: scope.radius
            color: side.on ? appTheme.surface1 : sideHover.hovered ? appTheme.surface0 : "transparent"
        }
        Text {
            id: label
            anchors.centerIn: parent
            text: side.text
            color: side.on ? appTheme.foreground : appTheme.subtext0
            font.pixelSize: scope.px(11)
        }
        HoverHandler { id: sideHover; cursorShape: Qt.PointingHandCursor }
        TapHandler { gesturePolicy: TapHandler.ReleaseWithinBounds; onTapped: side.tapped() }
        ToolTip.visible: sideHover.hovered
        ToolTip.delay: 600
        ToolTip.text: tip
    }
    Row {
        id: sides
        Side {
            objectName: "queueScopeHere"
            text: qsTr("This repo")
            tip: qsTr("The focused pane's queue")
            on: !!scope.panel && !scope.panel.all
            onTapped: scope.panel.setAll(false)
        }
        Side {
            objectName: "queueScopeAll"
            text: qsTr("All")
            tip: qsTr("Every repository with open work")
            on: !!scope.panel && scope.panel.all
            onTapped: scope.panel.setAll(true)
        }
    }
}
