import QtQuick
import QtQuick.Controls
import QtQuick.Shapes

// An item's evidence pictures, one at a time and large, over the whole
// Cortland window (QueueView.openEvidence). → and ← go through them, round at
// the ends; a click on the picture shows it at its own size, and another fits
// it again; Esc, the X or a click beside it closes it. It's modal and takes
// every key, so nothing gets to what's behind it, and what had the keyboard
// there has it again after.
Popup {
    id: viewer
    objectName: "queuePictureViewer"
    property var qv
    property var pictures: []   // queue_show's evidence that are images
    property int index: 0
    property bool fullSize: false
    readonly property var picture: pictures[index] || null
    // The Image of the one shown.
    readonly property Item shownImage: images.count > index ? images.itemAt(index) : null

    function show(list, at) {
        pictures = list
        index = at
        fit()
        open()
    }
    // To the next (1) or the previous (-1).
    function step(by) {
        if (pictures.length < 2) return
        index = (index + by + pictures.length) % pictures.length
        fit()
    }
    // The item was read again: the same picture stays, among those it has now.
    function update(list) {
        if (!opened || !picture) return
        const key = l => JSON.stringify(l.map(p => [p.name, p.path]))
        const at = list.findIndex(p => p.path === picture.path)
        if (at < 0 || key(list) === key(pictures)) return
        pictures = list
        index = at
    }
    function fit() { fullSize = false; toTopLeft() }
    function toTopLeft() {
        flick.cancelFlick()
        flick.contentX = 0
        flick.contentY = 0
    }

    parent: Overlay.overlay
    width: parent ? parent.width : 0
    height: parent ? parent.height : 0
    margins: 0
    padding: 0
    modal: true
    dim: false
    focus: true
    closePolicy: Popup.NoAutoClose
    enter: null
    exit: null
    onClosed: pictures = []   // and with them what's in memory

    background: Rectangle {
        objectName: "queuePictureBackdrop"
        color: Qt.rgba(0, 0, 0, 0.88)
    }

    // The keys stay here when something behind asks for them, such as a tab
    // that opens by itself; a dialog over this one may have them.
    Connections {
        target: viewer.opened ? keys.Window.window : null
        function onActiveFocusItemChanged() { Qt.callLater(viewer.keepKeys) }
    }
    function keepKeys() {
        const window = keys.Window.window
        if (!opened || !window || keys.activeFocus) return
        for (let i = window.activeFocusItem; i; i = i.parent) if (i === parent) return
        keys.forceActiveFocus()
    }

    component RoundButton: Rectangle {
        id: button
        property string name: ""
        property var lines: []   // the icon's, in a 16 by 16 box
        signal clicked()
        width: 40
        height: 40
        radius: 20
        color: Qt.rgba(1, 1, 1, mouse.pressed ? 0.34 : mouse.containsMouse ? 0.26 : 0.16)
        Accessible.role: Accessible.Button
        Accessible.name: name
        Accessible.onPressAction: clicked()
        Shape {
            anchors.centerIn: parent
            width: 16
            height: 16
            preferredRendererType: Shape.CurveRenderer
            ShapePath {
                strokeColor: "white"
                strokeWidth: 2
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                joinStyle: ShapePath.RoundJoin
                PathMultiline { paths: button.lines }
            }
        }
        MouseArea {
            id: mouse
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: button.clicked()
        }
        ToolTip.visible: mouse.containsMouse
        ToolTip.delay: 600
        ToolTip.text: name
    }

    contentItem: Item {
        id: keys
        focus: true
        // Cortland's shortcuts are for the whole application, and would work
        // through a modal popup: taken here, each comes as a key instead.
        Keys.onShortcutOverride: (event) => event.accepted = true
        Keys.onPressed: (event) => {
            event.accepted = true
            if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.ShiftModifier | Qt.MetaModifier)) return
            if (event.key === Qt.Key_Escape) viewer.close()
            else if (event.key === Qt.Key_Right) viewer.step(1)
            else if (event.key === Qt.Key_Left) viewer.step(-1)
        }
        Keys.onReleased: (event) => event.accepted = true

        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            onClicked: (mouse) => { if (mouse.button === Qt.LeftButton) viewer.close() }
            onWheel: (wheel) => wheel.accepted = true
        }

        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.verticalCenter: closeButton.verticalCenter
            spacing: 12
            Text {
                objectName: "queuePictureName"
                // Between the corner's button and the same room at the left.
                width: Math.min(implicitWidth, Math.max(0, keys.width - 128 - (count.visible ? count.width + parent.spacing : 0)))
                text: viewer.picture ? viewer.picture.name : ""
                textFormat: Text.PlainText
                elide: Text.ElideMiddle
                maximumLineCount: 1
                color: "white"
                font.pixelSize: viewer.qv.px(13)
                font.weight: Font.DemiBold
            }
            Text {
                id: count
                objectName: "queuePictureCount"
                visible: viewer.pictures.length > 1
                text: qsTr("%1 of %2").arg(viewer.index + 1).arg(viewer.pictures.length)
                color: Qt.rgba(1, 1, 1, 0.7)
                font.pixelSize: viewer.qv.px(13)
                font.features: { "tnum": 1 }
            }
        }

        Flickable {
            id: flick
            objectName: "queuePictureFlick"
            anchors.fill: parent
            anchors.topMargin: 64
            anchors.bottomMargin: 24
            anchors.leftMargin: 64
            anchors.rightMargin: 64
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            readonly property size own: viewer.shownImage ? viewer.shownImage.own : Qt.size(0, 0)
            readonly property real scaling: viewer.fullSize || own.width <= 0 || own.height <= 0 ? 1
                : Math.min(1, width / own.width, height / own.height)
            contentWidth: Math.max(width, viewer.fullSize ? own.width : 0)
            contentHeight: Math.max(height, viewer.fullSize ? own.height : 0)
            ScrollBar.vertical: ScrollBar {}
            ScrollBar.horizontal: ScrollBar {}

            MouseArea {
                width: flick.contentWidth
                height: flick.contentHeight
                onClicked: (mouse) => {
                    const i = viewer.shownImage
                    if (i && i.shows && i.contains(mapToItem(i, mouse.x, mouse.y))) {
                        viewer.fullSize = !viewer.fullSize
                        viewer.toTopLeft()
                    } else viewer.close()
                }
            }
            // One for each picture, so none can show under another's name. Only
            // the one shown and its neighbours have a source, and so are in memory.
            Repeater {
                id: images
                model: viewer.pictures
                delegate: Image {
                    required property int index
                    required property var modelData
                    readonly property bool current: index === viewer.index
                    readonly property int away: Math.abs(index - viewer.index)
                    readonly property bool near: away <= 1 || away === viewer.pictures.length - 1
                    readonly property size own: Qt.size(implicitWidth, implicitHeight)
                    readonly property bool shows: status === Image.Ready
                    objectName: "queuePicture:" + modelData.name
                    visible: current && shows
                    source: near ? "image://queuepicture/" + encodeURIComponent(modelData.path) : ""
                    asynchronous: true
                    cache: false
                    smooth: true
                    mipmap: true
                    width: Math.max(1, Math.round(implicitWidth * flick.scaling))
                    height: Math.max(1, Math.round(implicitHeight * flick.scaling))
                    x: Math.round((flick.contentWidth - width) / 2)
                    y: Math.round((flick.contentHeight - height) / 2)
                    Accessible.role: Accessible.Graphic
                    Accessible.name: modelData.name
                }
            }
        }
        Text {
            objectName: "queuePictureProblem"
            anchors.centerIn: flick
            width: Math.min(implicitWidth, flick.width)
            visible: !!viewer.shownImage && viewer.shownImage.status === Image.Error
            text: qsTr("This picture can't be shown.")
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignHCenter
            color: Qt.rgba(1, 1, 1, 0.85)
            font.pixelSize: viewer.qv.px(15)
        }

        RoundButton {
            objectName: "queuePicturePrevious"
            visible: viewer.pictures.length > 1
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.verticalCenter: flick.verticalCenter
            name: qsTr("Previous picture")
            lines: [[Qt.point(10, 2), Qt.point(4, 8), Qt.point(10, 14)]]
            onClicked: viewer.step(-1)
        }
        RoundButton {
            objectName: "queuePictureNext"
            visible: viewer.pictures.length > 1
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: flick.verticalCenter
            name: qsTr("Next picture")
            lines: [[Qt.point(6, 2), Qt.point(12, 8), Qt.point(6, 14)]]
            onClicked: viewer.step(1)
        }
        RoundButton {
            id: closeButton
            objectName: "queuePictureClose"
            anchors.top: parent.top
            anchors.topMargin: 12
            anchors.right: parent.right
            anchors.rightMargin: 12
            name: qsTr("Close")
            lines: [[Qt.point(3, 3), Qt.point(13, 13)], [Qt.point(13, 3), Qt.point(3, 13)]]
            onClicked: viewer.close()
        }
    }
}
