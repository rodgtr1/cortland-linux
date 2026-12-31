import QtQuick

// The queue view's pill button (QueueView.qml, QueueDrawer.qml), as in the
// mock: filled for the action that moves an item on, outlined otherwise, red
// text for Drop.
Rectangle {
    id: pill
    // The QueueView, for its colors and scale.
    property var qv
    property string text
    property bool primary: false
    property bool danger: false
    property color fill: qv.cNeeds
    // Its outline, and its fill when hovered.
    property color edge: qv.cBorder
    property color line: qv.cLine
    property bool shown: true
    // A glyph before the text: "play" or "pause" (the runner's button).
    property string glyph: ""
    // The mock's 36 px; 32 on the Needs you cards; 28 in the sidebar.
    property int size: qv.narrow ? 28 : 36
    // Another label it switches to (Drop's "Click again to drop"): wide enough for either
    // from the start, so the switch doesn't wrap it onto the next line of its
    // Flow, away from where the second tap lands.
    property string reserveText: ""
    // Its click is at work. Looks disabled, but keeps taking taps and does
    // nothing with them: a disabled item lets them through to what's under
    // it, so a double click on Mark ready would open the item's drawer.
    property bool pending: false
    // The room it has, where that can be less than its label takes (a narrow
    // sidebar with large text): its padding gives way first, then the label
    // elides.
    property real maxWidth: Infinity
    // What it takes besides its label, and its label's font, so a layout can
    // tell how wide another label would make it.
    readonly property real chrome: 2 * qv.px(primary ? (size > 32 ? 18 : 14) : (size > 32 ? 16 : 12))
                                   + (glyph ? qv.px(10) + content.spacing - qv.px(2) : 0)
    readonly property alias labelFont: label.font
    readonly property alias hovered: hover.hovered
    signal clicked()

    visible: shown
    implicitWidth: Math.min(maxWidth, chrome + Math.max(label.implicitWidth, reserve.implicitWidth))
    Text { id: reserve; visible: false; font: label.font; text: pill.reserveText }
    implicitHeight: qv.px(size)
    radius: height / 2
    color: primary ? fill : (hover.hovered ? line : "transparent")
    border.width: primary ? 0 : 1
    border.color: edge
    opacity: enabled && !pending ? (tap.pressed ? 0.8 : 1) : 0.5
    Row {
        id: content
        anchors.centerIn: parent
        spacing: pill.qv.px(7)
        Item {
            visible: pill.glyph.length > 0
            anchors.verticalCenter: parent.verticalCenter
            width: pill.qv.px(10); height: width
            Canvas {  // the mock's play triangle, or two pause bars
                anchors.fill: parent
                readonly property color ink: label.color
                readonly property string what: pill.glyph
                onInkChanged: requestPaint()
                onWhatChanged: requestPaint()
                onWidthChanged: requestPaint()
                onPaint: {
                    const c = getContext("2d")
                    c.reset()
                    c.fillStyle = ink
                    const w = width, h = height
                    if (what === "play") {
                        c.beginPath()
                        c.moveTo(w * 0.2, h * 0.1); c.lineTo(w * 0.9, h * 0.5); c.lineTo(w * 0.2, h * 0.9)
                        c.closePath()
                        c.fill()
                    } else if (what === "pause") {
                        c.fillRect(w * 0.15, h * 0.1, w * 0.25, h * 0.8)
                        c.fillRect(w * 0.6, h * 0.1, w * 0.25, h * 0.8)
                    }
                }
            }
        }
        Text {
            id: label
            anchors.verticalCenter: parent.verticalCenter
            text: pill.text
            width: Math.min(implicitWidth, Math.max(0, pill.maxWidth - 2 * pill.qv.px(6)
                                                       - (pill.glyph ? pill.qv.px(10) + content.spacing : 0)))
            elide: Text.ElideRight
            color: pill.primary ? pill.qv.cOnFill : pill.danger ? pill.qv.cDanger : pill.qv.cText
            font.pixelSize: pill.qv.px(pill.size > 32 ? 13 : 12)
            font.weight: pill.primary ? Font.DemiBold : Font.Normal
        }
    }
    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
    // ReleaseWithinBounds takes the press for itself, so a tap on the button
    // never also reaches a handler on what's under it (a line, a card); the
    // view says it was pressed instead (QueueView.press), and holds its
    // refreshes until it's let go: one mid-press would replace this button.
    TapHandler {
        id: tap
        gesturePolicy: TapHandler.ReleaseWithinBounds
        onPressedChanged: pill.qv.press(pressed)
        onTapped: if (!pill.pending) pill.clicked()
    }
    Component.onDestruction: if (tap.pressed && pill.qv) pill.qv.press(false)
}
