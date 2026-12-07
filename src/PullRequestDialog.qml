import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// Open PR: title and body prefilled from the branch's commits, a Draft box,
// and Create, which pushes the branch when needed and runs `gh pr create`
// (prModel). Shared by the Changes panel and the changes pane. It stays on the
// worktree it was opened for, whichever is selected since.
ThemedDialog {
    id: dialog
    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    // Open until gh answers, or a failure would never be seen.
    closePolicy: busy ? Popup.NoAutoClose : Popup.CloseOnEscape | Popup.CloseOnPressOutside
    implicitWidth: Math.min(560, (parent ? parent.width : 600) - 80)
    title: base.length > 0
           ? qsTr("Open pull request into %1").arg(base)
           : qsTr("Open pull request")

    property string root: ""
    property string branch: ""
    property string base: ""
    property string failure: ""
    property bool waitingForDraft: false
    property bool busy: false

    function ask() {
        root = prModel.repositoryRoot
        branch = prModel.branch
        base = prModel.defaultBranch
        failure = ""
        busy = false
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
        function onCreateDraftReady(title, body, root) {
            if (!dialog.waitingForDraft || root !== dialog.root) return
            dialog.waitingForDraft = false
            if (titleField.text.length === 0) titleField.text = title
            if (bodyField.text.length === 0) bodyField.text = body
        }
        function onCreated(url, root) {
            if (root !== dialog.root || !dialog.busy) return
            dialog.busy = false
            dialog.close()
        }
        function onCreateFailed(error, root) {
            if (root !== dialog.root || !dialog.busy) return
            dialog.busy = false
            dialog.failure = error
        }
    }

    Column {
        width: dialog.availableWidth
        spacing: 8
        Label {
            text: qsTr("Branch %1").arg(dialog.branch)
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
            onClicked: {
                dialog.failure = ""
                dialog.busy = true
                prModel.create(titleField.text, bodyField.text, draftBox.checked, dialog.root, dialog.base)
            }
        }
    }
}
