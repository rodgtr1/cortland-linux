import QtQuick
import QtQuick.Controls

// The one-line input used in dialogs: a bordered box with even padding, the
// accent border on focus, and the placeholder drawn at the text's own inset
// (Material's floating placeholder sits against the top edge in a dialog).
TextField {
    id: field
    implicitHeight: 36
    leftPadding: 10
    rightPadding: 10
    topPadding: 0
    bottomPadding: 0
    verticalAlignment: TextInput.AlignVCenter
    font.pixelSize: 13
    color: appTheme.foreground
    selectByMouse: true
    selectionColor: appTheme.accent
    selectedTextColor: appTheme.accentForeground
    placeholderTextColor: "transparent"
    background: Rectangle {
        radius: Math.min(4, appTheme.radius)
        color: appTheme.background
        border.color: field.activeFocus ? appTheme.accent : appTheme.surface0
        opacity: field.enabled ? 1 : 0.6
        Text {
            x: field.leftPadding
            width: parent.width - field.leftPadding - field.rightPadding
            anchors.verticalCenter: parent.verticalCenter
            visible: field.text.length === 0 && field.preeditText.length === 0
            text: field.placeholderText
            color: appTheme.overlay0
            font: field.font
            elide: Text.ElideRight
        }
    }
}
