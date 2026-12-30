import QtQuick

// What needs a look before the work is accepted (queueverification.h's
// `exceptions`), a line each and always in view: the review box, the drawer,
// the Needs you cards and Stack ready.
Column {
    id: list
    property var qv
    property var exceptions: []
    property string alarm: ""    // the one in red (its checks failed)
    property string prefix: ""   // whose they are, where that isn't clear
    property bool whole: false   // never cut short
    property bool links: false   // a tap opens what they're about
    signal tapped(string text)

    visible: exceptions.length > 0
    spacing: qv.px(4)
    Repeater {
        model: list.exceptions
        delegate: Item {  // a TapHandler right on a Text in a Flickable never fires
            id: row
            required property var modelData
            required property int index
            objectName: list.objectName ? list.objectName + ":" + index : ""
            width: list.width
            height: label.implicitHeight
            Text {
                id: label
                objectName: row.objectName ? row.objectName + ":text" : ""
                width: parent.width
                text: list.prefix + row.modelData
                textFormat: Text.PlainText
                color: row.modelData === list.alarm ? list.qv.cDanger : list.qv.cBlocked
                wrapMode: Text.Wrap
                maximumLineCount: list.whole ? 100000 : 4
                elide: Text.ElideRight
                font.pixelSize: list.qv.px(12)
            }
            HoverHandler { enabled: list.links; cursorShape: Qt.PointingHandCursor }
            TapHandler {
                enabled: list.links
                gesturePolicy: TapHandler.ReleaseWithinBounds
                onPressedChanged: list.qv.press(pressed)
                onTapped: list.tapped(row.modelData)
            }
        }
    }
}
