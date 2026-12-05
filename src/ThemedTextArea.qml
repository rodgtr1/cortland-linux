import QtQuick
import QtQuick.Controls

// The multi-line input used in dialogs, matching ThemedTextField: a bordered,
// scrolling box with even padding and a placeholder at the text's inset.
Rectangle {
    id: box
    property alias text: area.text
    property alias placeholderText: hint.text
    property alias textArea: area
    implicitHeight: 140
    radius: Math.min(4, appTheme.radius)
    color: appTheme.background
    border.color: area.activeFocus ? appTheme.accent : appTheme.surface0
    opacity: enabled ? 1 : 0.6

    function forceActiveFocus() { area.forceActiveFocus() }

    ScrollView {
        anchors.fill: parent
        anchors.margins: 1
        TextArea {
            id: area
            wrapMode: TextEdit.Wrap
            leftPadding: 10
            rightPadding: 10
            topPadding: 8
            bottomPadding: 8
            font.pixelSize: 13
            color: appTheme.foreground
            selectByMouse: true
            selectionColor: appTheme.accent
            selectedTextColor: appTheme.accentForeground
            background: null
            Text {
                id: hint
                x: area.leftPadding
                y: area.topPadding
                width: area.width - area.leftPadding - area.rightPadding
                visible: area.text.length === 0 && area.preeditText.length === 0
                color: appTheme.overlay0
                font: area.font
                wrapMode: Text.WordWrap
            }
        }
    }
}
