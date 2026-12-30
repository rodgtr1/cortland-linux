import QtQuick
import QtQuick.Controls

// The pictures an item's worker left (QueueDrawer.qml), as thumbnails in a
// wrapping row; a tap opens one.
Flow {
    id: thumbs
    property var qv
    property var pictures: []   // queue_show's evidence that are images

    visible: pictures.length > 0
    spacing: qv.px(8)
    Repeater {
        model: thumbs.pictures
        delegate: Column {
            id: thumb
            required property var modelData
            objectName: "queueEvidenceThumb:" + modelData.name
            width: Math.min(thumbs.qv.px(120), thumbs.width)
            spacing: thumbs.qv.px(4)
            Rectangle {
                width: parent.width
                height: thumbs.qv.px(80)
                radius: 6
                color: thumbs.qv.cLine
                border.width: 1
                border.color: thumbHover.hovered ? thumbs.qv.cRunning : thumbs.qv.cLine
                clip: true
                Image {
                    anchors.fill: parent
                    anchors.margins: 1
                    source: thumbs.qv.fileUrl(thumb.modelData.path)
                    sourceSize.width: thumbs.qv.px(240)
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    cache: false
                }
            }
            Text {
                width: parent.width
                text: thumb.modelData.name
                textFormat: Text.PlainText
                color: thumbs.qv.cSub
                wrapMode: Text.Wrap
                font.pixelSize: thumbs.qv.px(11)
            }
            HoverHandler { id: thumbHover; cursorShape: Qt.PointingHandCursor }
            TapHandler {
                gesturePolicy: TapHandler.ReleaseWithinBounds
                onPressedChanged: thumbs.qv.press(pressed)
                onTapped: thumbs.qv.openEvidence(thumb.modelData)
            }
            ToolTip.visible: thumbHover.hovered
            ToolTip.delay: 600
            ToolTip.text: thumb.modelData.path
        }
    }
}
