import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// Open PR: title and body prefilled from the branch's commits, a Draft box,
// and Create, which pushes the branch when needed and runs `gh pr create`
// (prModel). Shared by the Git panel and the changes pane.
ThemedDialog {
    id: dialog
    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    implicitWidth: Math.min(560, (parent ? parent.width : 600) - 80)
    title: prModel.defaultBranch.length > 0
           ? qsTr("Open pull request into %1").arg(prModel.defaultBranch)
           : qsTr("Open pull request")

    property string failure: ""
    property bool waitingForDraft: false
    readonly property bool busy: prModel.operation === "create"

    function ask() {
        failure = ""
        titleField.text = ""
        bodyField.text = ""
        draftBox.checked = false
        waitingForDraft = true
        prModel.prepareCreate()
        open()
        titleField.forceActiveFocus()
    }

    Connections {
        target: prModel
        function onCreateDraftReady(title, body) {
            if (!dialog.waitingForDraft) return
            dialog.waitingForDraft = false
            if (titleField.text.length === 0) titleField.text = title
            if (bodyField.text.length === 0) bodyField.text = body
        }
        function onCreated(url) { dialog.close() }
        function onCreateFailed(error) { dialog.failure = error }
    }

    Column {
        width: dialog.availableWidth
        spacing: 8
        Label {
            text: qsTr("Branch %1").arg(prModel.branch)
            color: appTheme.overlay0
            font.pixelSize: 12
        }
        Label {
            text: qsTr("Title")
            color: appTheme.foreground
            font.pixelSize: 12
        }
        ThemedTextField {
            id: titleField
            width: parent.width
            placeholderText: qsTr("What this pull request does")
            enabled: !dialog.busy
        }
        Item { width: 1; height: 2 }
        Label {
            text: qsTr("Description")
            color: appTheme.foreground
            font.pixelSize: 12
        }
        ThemedTextArea {
            id: bodyField
            width: parent.width
            height: 160
            placeholderText: qsTr("Optional. Shown as the pull request's body on GitHub.")
            enabled: !dialog.busy
        }
        CheckBox {
            id: draftBox
            text: qsTr("Draft")
            enabled: !dialog.busy
        }
        Label {
            visible: dialog.failure.length > 0
            width: parent.width
            text: dialog.failure
            color: appTheme.error
            wrapMode: Text.WordWrap
        }
    }

    footer: DialogButtonBox {
        Button {
            text: qsTr("Cancel")
            flat: true
            enabled: !dialog.busy
            DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
        }
        Button {
            text: dialog.busy ? qsTr("Creating…") : qsTr("Create")
            flat: true
            enabled: !dialog.busy && titleField.text.trim().length > 0
            // Not AcceptRole: the dialog stays open until gh answers.
            onClicked: { dialog.failure = ""; prModel.create(titleField.text, bodyField.text, draftBox.checked) }
        }
    }
}
