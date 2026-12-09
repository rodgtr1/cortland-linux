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
    property bool shown: true
    // The mock's 36 px; 32 on the Needs you cards; 28 in the sidebar.
    property int size: qv.narrow ? 28 : 36
    readonly property alias hovered: hover.hovered
    signal clicked()

    visible: shown
    implicitWidth: label.implicitWidth + 2 * qv.px(primary ? (size > 32 ? 18 : 14) : (size > 32 ? 16 : 12))
    implicitHeight: qv.px(size)
    radius: height / 2
    color: primary ? fill : (hover.hovered ? qv.cLine : "transparent")
    border.width: primary ? 0 : 1
    border.color: qv.cBorder
    opacity: enabled ? (tap.pressed ? 0.8 : 1) : 0.5
    Text {
        id: label
        anchors.centerIn: parent
        text: pill.text
        color: pill.primary ? pill.qv.cOnFill : pill.danger ? pill.qv.cDanger : pill.qv.cText
        font.pixelSize: pill.qv.px(pill.size > 32 ? 13 : 12)
        font.weight: pill.primary ? Font.DemiBold : Font.Normal
    }
    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
    TapHandler { id: tap; onTapped: pill.clicked() }
}
