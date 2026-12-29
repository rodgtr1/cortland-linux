import QtQuick

// A section of the queue's drawer in one row, its name and a few words of
// what's in it, that opens on a click (QueueDrawer.qml).
Column {
    id: fold
    property var qv
    property string title
    property string summary   // beside the title while it's closed, or under it where it doesn't fit
    property bool open: false
    default property alias content: body.data
    property alias pinned: always.data  // under the row, open or not, while hasPinned
    property bool hasPinned: false
    signal toggled()
    // Its size as it is now, rather than with the next frame.
    function settle() { always.forceLayout(); body.forceLayout(); fold.forceLayout() }

    width: parent ? parent.width : 0

    Rectangle { width: parent.width; height: 1; color: fold.qv.cLine }
    Item {
        id: row
        readonly property bool below: said.visible && said.implicitWidth > width - name.x - name.width - fold.qv.px(12)
        objectName: fold.objectName ? fold.objectName + "Row" : ""
        width: parent.width
        height: Math.max(fold.qv.px(36), name.implicitHeight + (below ? said.height + fold.qv.px(2) : 0) + fold.qv.px(16))
        Accessible.role: Accessible.Button
        Accessible.name: fold.title
        Accessible.onPressAction: fold.toggled()
        Text {
            id: chevron
            anchors.verticalCenter: name.verticalCenter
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
            x: fold.qv.px(22)
            y: row.below ? fold.qv.px(8) : (parent.height - height) / 2
            width: Math.min(implicitWidth, parent.width - x)
            text: fold.title
            wrapMode: Text.WordWrap
            color: rowHover.hovered ? fold.qv.cText : fold.qv.cSub
            font.pixelSize: fold.qv.px(13)
            font.weight: Font.DemiBold
        }
        Text {
            id: said
            objectName: fold.objectName ? fold.objectName + "Summary" : ""
            x: row.below ? name.x : parent.width - width
            y: row.below ? name.y + name.height + fold.qv.px(2) : (parent.height - height) / 2
            width: Math.min(implicitWidth, parent.width - name.x)
            visible: !fold.open && text.length > 0
            text: fold.summary
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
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
        id: always
        x: fold.qv.px(22)
        width: parent.width - x
        spacing: fold.qv.px(6)
        bottomPadding: fold.qv.px(10)
        visible: fold.hasPinned
    }
    Column {
        id: body
        visible: fold.open
        width: parent.width
        spacing: fold.qv.px(8)
        bottomPadding: fold.qv.px(16)
    }
}
