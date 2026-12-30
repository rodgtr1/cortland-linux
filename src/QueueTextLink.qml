import QtQuick

// A text link in the queue. Its handlers sit on an Item around the Text: a
// Text takes the press from a TapHandler on itself, which then never taps.
Item {
    id: link
    property var qv
    property alias text: label.text
    signal tapped()

    implicitWidth: label.implicitWidth
    implicitHeight: label.implicitHeight
    width: Math.min(implicitWidth, parent ? parent.width : implicitWidth)
    height: label.height
    Accessible.role: Accessible.Button
    Accessible.name: text
    Accessible.onPressAction: link.tapped()
    Text {
        id: label
        width: link.width
        color: hover.hovered ? link.qv.cText : link.qv.cRunning
        wrapMode: Text.Wrap
        font.pixelSize: link.qv.px(12)
        font.weight: Font.Medium
    }
    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
    TapHandler {
        gesturePolicy: TapHandler.ReleaseWithinBounds
        onPressedChanged: link.qv.press(pressed)
        onTapped: link.tapped()
    }
}
