import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Find in a pane's scrollback: Enter for the next match up, Shift+Enter for
// the next one down, Esc to close. Matches are case-insensitive for ASCII
// letters, as the engine compares them.
Rectangle {
    id: bar
    // The TerminalView being searched.
    property var view
    property int index: 0
    property int total: 0
    signal closed()

    width: Math.min(parent ? parent.width - 16 : 360, row.implicitWidth + 16)
    height: 40
    radius: Math.min(6, appTheme.radius)
    color: appTheme.surface
    border.color: Qt.rgba(appTheme.foreground.r, appTheme.foreground.g, appTheme.foreground.b, 0.12)
    Material.roundedScale: appTheme.radius

    function open() {
        visible = true
        field.forceActiveFocus()
        field.selectAll()
        if (field.text.length > 0) search(1)
    }

    function close() {
        visible = false
        view.endFind()
        index = 0
        total = 0
        closed()
    }

    function search(direction) {
        const r = view.find(field.text, direction)
        index = r.index
        total = r.total
    }

    RowLayout {
        id: row
        anchors.verticalCenter: parent.verticalCenter
        anchors.left: parent.left
        anchors.leftMargin: 8
        spacing: 2

        TextField {
            id: field
            Layout.preferredWidth: 220
            Layout.preferredHeight: 32
            topPadding: 4
            bottomPadding: 4
            font.pixelSize: 13
            placeholderText: qsTr("Find in terminal")
            onTextEdited: bar.search(1)
            Keys.onPressed: (event) => {
                if (event.key === Qt.Key_Escape) {
                    bar.close()
                    event.accepted = true
                } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                    if (field.text.length > 0) bar.search(event.modifiers & Qt.ShiftModifier ? -1 : 1)
                    event.accepted = true
                }
            }
        }

        Label {
            Layout.leftMargin: 6
            Layout.minimumWidth: 64
            visible: field.text.length > 0
            text: bar.total === 0 ? qsTr("No matches")
                                  : qsTr("%1 of %2").arg(bar.index.toLocaleString(Qt.locale(), 'f', 0))
                                                    .arg(bar.total.toLocaleString(Qt.locale(), 'f', 0))
            color: appTheme.foreground
            opacity: 0.7
            font.pixelSize: 12
        }

        component BarButton: Label {
            id: button
            signal clicked()
            property string tip: ""
            Layout.preferredWidth: 26
            Layout.preferredHeight: 26
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            color: appTheme.foreground
            opacity: hover.hovered ? 1 : 0.65
            font.pixelSize: 14
            HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: button.clicked() }
            ToolTip.visible: hover.hovered && tip.length > 0
            ToolTip.text: tip
            ToolTip.delay: 600
        }

        BarButton {
            text: "↑"
            tip: qsTr("Next match up (Enter)")
            onClicked: if (field.text.length > 0) bar.search(1)
        }
        BarButton {
            text: "↓"
            tip: qsTr("Next match down (Shift+Enter)")
            onClicked: if (field.text.length > 0) bar.search(-1)
        }
        BarButton {
            text: "×"
            tip: qsTr("Close (Esc)")
            onClicked: bar.close()
        }
    }
}
