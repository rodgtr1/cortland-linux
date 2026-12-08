import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// The question about a repository's .cortland/verify.toml that came from its
// remote (verify.h): which commands it would run, where it came from, and
// Allow once / Always allow for this repo / Don't run. It shows whatever
// verifyModel.prompt describes, one repository at a time; answering moves on
// to the next one waiting.
//
// Escape (or Open file) answers nothing: no checks run, and the question
// comes back when the next turn in that repository finishes, or from Review…
// in the changes pane or the Changes panel.
ThemedDialog {
    id: dialog
    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    closePolicy: Popup.CloseOnEscape
    implicitWidth: Math.min(560, (parent ? parent.width : 600) - 80)
    title: qsTr("Run this repository's checks?")

    signal openFile(string path)

    readonly property bool wanted: (verifyModel.prompt.root || "").length > 0
    // The repository shown, kept while the dialog closes.
    property string shownRoot: ""
    property var shown: ({})
    readonly property string mono: config.fontFamily.length > 0 ? config.fontFamily : "monospace"

    function sync() {
        const p = verifyModel.prompt
        if ((p.root || "").length > 0) {
            shownRoot = p.root
            shown = p
            if (!visible) Qt.callLater(() => { if (dialog.wanted && !dialog.visible) dialog.open() })
        } else if (visible) {
            close()
        }
    }
    // Every change of the model may change the question.
    Connections {
        target: verifyModel
        function onChanged() { dialog.sync() }
    }
    Component.onCompleted: sync()
    // Closed without an answer (Escape): ask again after the next turn.
    onClosed: {
        if (shownRoot.length > 0 && verifyModel.prompt.root === shownRoot) verifyModel.dismiss(shownRoot)
        Qt.callLater(sync)
    }

    Column {
        width: dialog.availableWidth
        spacing: 10

        Label {
            width: parent.width
            wrapMode: Text.WordWrap
            textFormat: Text.StyledText
            text: qsTr("<b>%1</b> has a .cortland/verify.toml file. It lists commands Cortland runs after each agent turn that changes files, to test the agent's work:")
                  .arg(String(dialog.shown.repoName || "").replace(/&/g, "&amp;").replace(/</g, "&lt;"))
        }
        // The commands, read-only and selectable.
        ThemedTextArea {
            id: commandsBox
            width: parent.width
            implicitHeight: Math.min(160, textArea.contentHeight + textArea.topPadding + textArea.bottomPadding + 2)
            text: (dialog.shown.commands || []).join("\n")
            textArea.readOnly: true
            textArea.font.family: dialog.mono
            textArea.font.pixelSize: 12
            textArea.wrapMode: TextEdit.WrapAnywhere
        }
        Label {
            width: parent.width
            wrapMode: Text.WordWrap
            text: (dialog.shown.declined
                   ? qsTr("Checks are off for this repository: you chose Don't run for this version of the file.") + " "
                   : "")
                  + qsTr("This file came with the repository from %1, so nothing has run yet. The commands run as you, on this machine.")
                    .arg((dialog.shown.remote || "").length > 0 ? dialog.shown.remote : qsTr("its remote"))
        }
        Label {
            visible: (dialog.shown.note || "").length > 0
            width: parent.width
            wrapMode: Text.WordWrap
            text: dialog.shown.note || ""
            color: appTheme.warning
        }
        Text {
            id: openLink
            text: qsTr("Open file")
            color: appTheme.accent
            font.pixelSize: 13
            font.underline: openHover.hovered
            HoverHandler { id: openHover; cursorShape: Qt.PointingHandCursor }
            TapHandler {
                onTapped: {
                    const path = dialog.shown.file
                    dialog.close()
                    dialog.openFile(path)
                }
            }
            ToolTip.visible: openHover.hovered
            ToolTip.delay: 500
            ToolTip.text: qsTr("Opens %1 in the editor. Nothing runs until you answer: Review… in the changes pane or the Changes panel asks again.")
                          .arg(dialog.shown.file || "")
        }
    }

    footer: Column {
        spacing: 0
        bottomPadding: 14
        DialogButtonBox {
            width: dialog.width
            alignment: Qt.AlignRight
            Button {
                text: qsTr("Don't run")
                flat: true
                onClicked: verifyModel.deny(dialog.shownRoot, dialog.shown.hash)
            }
            Button {
                // A headless worker's checks run in cortlandd, which reads saved answers.
                visible: !dialog.shown.answerOnly
                text: qsTr("Allow once")
                flat: true
                onClicked: verifyModel.allowOnce(dialog.shownRoot, dialog.shown.hash)
            }
            Button {
                text: qsTr("Always allow for this repo")
                flat: true
                highlighted: true
                onClicked: verifyModel.allowAlways(dialog.shownRoot, dialog.shown.hash)
            }
        }
        Label {
            width: dialog.width - 48
            x: 24
            horizontalAlignment: Text.AlignRight
            wrapMode: Text.WordWrap
            text: qsTr("If the file changes, Cortland asks again.")
            color: appTheme.overlay0
            font.pixelSize: 11
        }
    }
}
