import QtQuick
import QtQuick.Controls

// The line that folds Past runs (docs/queue.md, "Past runs"): its name and how
// many there are. In a queue (QueueView.qml) and on the page of all of them
// (QueuePage.qml).
Item {
    id: head
    objectName: "queuePastToggle"
    // The QueueView or QueuePage, for its colors and scale.
    property var qv
    property int count: 0
    property bool open: false
    signal toggled()

    width: parent ? parent.width : 0
    height: qv.px(26)
    Text {
        id: chevron
        anchors.verticalCenter: parent.verticalCenter
        width: head.qv.px(14)
        text: "›"
        rotation: head.open ? 90 : 0
        Behavior on rotation { NumberAnimation { duration: 150; easing.type: Easing.OutQuad } }
        color: hover.hovered ? head.qv.cText : head.qv.cSub
        font.pixelSize: head.qv.px(16)
        font.weight: Font.DemiBold
        horizontalAlignment: Text.AlignHCenter
    }
    Text {
        id: title
        x: chevron.width + head.qv.px(6)
        anchors.verticalCenter: parent.verticalCenter
        text: qsTr("Past runs")
        color: head.qv.cSub
        font.pixelSize: head.qv.px(12)
        font.weight: Font.DemiBold
        font.letterSpacing: head.qv.px(12) * 0.08
        font.capitalization: Font.AllUppercase
    }
    Text {
        objectName: "queuePastCount"
        anchors.left: title.right
        anchors.leftMargin: head.qv.px(10)
        anchors.verticalCenter: parent.verticalCenter
        text: String(head.count)
        color: head.qv.cMuted
        font.pixelSize: head.qv.px(12)
    }
    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
    TapHandler {  // as QueueView's Tap
        gesturePolicy: TapHandler.ReleaseWithinBounds
        onPressedChanged: head.qv.press(pressed)
        onTapped: head.toggled()
    }
    ToolTip.visible: hover.hovered
    ToolTip.delay: 600
    ToolTip.text: (head.open ? qsTr("Hide finished stacks and items") : qsTr("Show finished stacks and items")) + "\n"
                  + (config.queueRetainDays > 0
                     ? qsTr("Kept %1 days after they finish, then removed with their reports (branches stay)").arg(config.queueRetainDays)
                     : qsTr("Kept until you remove them ([queue] retain_days = 0)"))
}
