import QtQuick

// A section of the queue's drawer in one row, its name and a few words of
// what's in it, that opens on a click (QueueDrawer.qml).
Column {
    id: fold
    property var qv
    property string title
    property string summary   // beside the title while it's closed
    property bool open: false
    default property alias content: body.data
    signal toggled()
    // Its size as it is now, rather than with the next frame.
    function settle() { body.forceLayout(); fold.forceLayout() }

    width: parent ? parent.width : 0

    Rectangle { width: parent.width; height: 1; color: fold.qv.cLine }
    Item {
        objectName: fold.objectName ? fold.objectName + "Row" : ""
        width: parent.width
        height: Math.max(fold.qv.px(36), name.implicitHeight + fold.qv.px(16))
        Accessible.role: Accessible.Button
        Accessible.name: fold.title
        Accessible.onPressAction: fold.toggled()
        Text {
            id: chevron
            anchors.verticalCenter: parent.verticalCenter
            width: fold.qv.px(16)
            text: "›"
            rotation: fold.open ? 90 : 0
            transformOrigin: Item.Center
            horizontalAlignment: Text.AlignHCenter
            color: fold.qv.cSub
            font.pixelSize: fold.qv.px(15)
        }
        Text {
            id: name
            anchors.verticalCenter: parent.verticalCenter
            x: fold.qv.px(22)
            width: Math.min(implicitWidth, parent.width - x)
            text: fold.title
            wrapMode: Text.WordWrap
            color: rowHover.hovered ? fold.qv.cText : fold.qv.cSub
            font.pixelSize: fold.qv.px(13)
            font.weight: Font.DemiBold
        }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            anchors.right: parent.right
            width: Math.max(0, Math.min(implicitWidth, parent.width - name.x - name.width - fold.qv.px(12)))
            visible: !fold.open && width > fold.qv.px(24)
            text: fold.summary
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: fold.qv.cSub
            font.pixelSize: fold.qv.px(12)
        }
        HoverHandler { id: rowHover; cursorShape: Qt.PointingHandCursor }
        TapHandler {
            gesturePolicy: TapHandler.ReleaseWithinBounds
            onPressedChanged: fold.qv.press(pressed)
            onTapped: fold.toggled()
        }
    }
    Column {
        id: body
        visible: fold.open
        width: parent.width
        spacing: fold.qv.px(8)
        bottomPadding: fold.qv.px(16)
    }
}
