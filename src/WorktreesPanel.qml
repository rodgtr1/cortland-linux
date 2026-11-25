import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Worktrees of the current pane's repository: one isolated checkout per
// branch, so parallel agents never share a working tree.
Item {
    id: panel
    // The directory whose repository is shown: the focused pane's.
    property string directory: ""
    property string pendingRemove: ""

    onDirectoryChanged: if (visible) worktreeModel.refresh(directory)
    onVisibleChanged: if (visible) worktreeModel.refresh(directory)

    component SmallButton: Rectangle {
        id: sb
        property string label
        property bool primary: false
        property bool danger: false
        signal clicked()
        implicitWidth: sbText.implicitWidth + 16
        implicitHeight: Math.round(24 * config.sidebarTextScale)
        radius: Math.min(4, appTheme.radius)
        color: primary ? appTheme.accent : sbHover.hovered ? Qt.lighter(appTheme.background, 1.4) : appTheme.background
        opacity: enabled ? 1 : 0.5
        Text {
            id: sbText
            anchors.centerIn: parent
            text: sb.label
            color: sb.primary ? appTheme.accentForeground : sb.danger ? appTheme.palette(1) : appTheme.foreground
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
        }
        HoverHandler { id: sbHover; cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: if (sb.enabled) sb.clicked() }
    }

    Column {
        id: top
        x: 14
        width: parent.width - 28
        spacing: 8

        Text {
            width: parent.width
            text: worktreeModel.repositoryRoot.length > 0
                  ? worktreeModel.repositoryRoot.split("/").pop()
                  : qsTr("The focused pane isn't in a git repository.")
            color: appTheme.foreground
            opacity: worktreeModel.repositoryRoot.length > 0 ? 1 : 0.6
            font.pixelSize: Math.round(12 * config.sidebarTextScale)
            font.weight: worktreeModel.repositoryRoot.length > 0 ? Font.Medium : Font.Normal
            wrapMode: Text.WordWrap
        }

        // A new worktree, optionally with an agent started in it.
        Column {
            visible: worktreeModel.repositoryRoot.length > 0
            width: parent.width
            spacing: 6
            Rectangle {
                width: parent.width
                height: Math.round(28 * config.sidebarTextScale)
                radius: Math.min(4, appTheme.radius)
                color: appTheme.background
                border.color: branchInput.activeFocus ? appTheme.accent : appTheme.muted
                TextInput {
                    id: branchInput
                    anchors.fill: parent
                    anchors.leftMargin: 8
                    anchors.rightMargin: 8
                    verticalAlignment: TextInput.AlignVCenter
                    color: appTheme.foreground
                    selectionColor: appTheme.accent
                    font.pixelSize: Math.round(12 * config.sidebarTextScale)
                    clip: true
                    onAccepted: createButton.clicked()
                    Text {
                        visible: branchInput.text.length === 0
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("New branch, e.g. feature/login")
                        color: appTheme.foreground
                        opacity: 0.4
                        font.pixelSize: Math.round(12 * config.sidebarTextScale)
                    }
                }
            }
            Row {
                spacing: 6
                SmallButton {
                    id: createButton
                    label: qsTr("Create")
                    primary: true
                    enabled: branchInput.text.trim().length > 0 && !worktreeModel.busy
                    onClicked: { worktreeModel.create(branchInput.text, agentChoice.value); branchInput.text = "" }
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("and run")
                    color: appTheme.foreground
                    opacity: 0.6
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                }
                Repeater {
                    id: agentChoice
                    property string value: ""
                    model: [{ id: "", label: qsTr("a shell") }, { id: "claude", label: "claude" }, { id: "codex", label: "codex" }]
                    delegate: Text {
                        required property var modelData
                        anchors.verticalCenter: parent ? parent.verticalCenter : undefined
                        text: modelData.label
                        color: agentChoice.value === modelData.id ? appTheme.accent : appTheme.foreground
                        opacity: agentChoice.value === modelData.id ? 1 : 0.6
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        font.underline: agentChoice.value === modelData.id
                        TapHandler { onTapped: agentChoice.value = modelData.id }
                    }
                }
            }
        }

        Text {
            visible: worktreeModel.message.length > 0
            width: parent.width
            text: worktreeModel.message
            color: appTheme.palette(3)
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            wrapMode: Text.WordWrap
            TapHandler { onTapped: worktreeModel.clearMessage() }
        }
        Text {
            visible: worktreeModel.busy
            text: qsTr("Working…")
            color: appTheme.foreground
            opacity: 0.6
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
        }
    }

    ListView {
        anchors.top: top.bottom
        anchors.topMargin: 10
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: footer.top
        clip: true
        spacing: 2
        model: worktreeModel.worktrees
        boundsBehavior: Flickable.StopAtBounds

        delegate: Rectangle {
            id: row
            required property var modelData
            width: ListView.view.width
            height: rowColumn.implicitHeight + 14
            color: rowHover.hovered ? Qt.lighter(appTheme.surface, 1.12) : "transparent"
            HoverHandler { id: rowHover }

            Column {
                id: rowColumn
                x: 14
                y: 7
                width: parent.width - 28
                spacing: 4
                Row {
                    spacing: 6
                    Text {
                        text: row.modelData.branch.length > 0 ? row.modelData.branch : qsTr("(detached)")
                        color: appTheme.foreground
                        font.pixelSize: Math.round(12 * config.sidebarTextScale)
                        font.weight: Font.Medium
                    }
                    Text {
                        visible: row.modelData.primary
                        text: qsTr("main checkout")
                        color: appTheme.foreground
                        opacity: 0.5
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    }
                    Text {
                        visible: row.modelData.dirty
                        text: qsTr("● uncommitted")
                        color: appTheme.palette(3)
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    }
                }
                Text {
                    width: parent.width
                    text: row.modelData.head + "  " + row.modelData.path.replace(/^\/home\/[^/]+/, "~")
                    color: appTheme.foreground
                    opacity: 0.5
                    font.pixelSize: Math.round(10 * config.sidebarTextScale)
                    elide: Text.ElideMiddle
                }
                Row {
                    visible: rowHover.hovered || panel.pendingRemove === row.modelData.branch
                    spacing: 6
                    SmallButton { label: qsTr("Open"); onClicked: win.openWorktree(row.modelData.path, "") }
                    SmallButton {
                        visible: !row.modelData.primary && row.modelData.branch.length > 0
                        label: qsTr("Merge into main")
                        enabled: !worktreeModel.busy
                        onClicked: worktreeModel.merge(row.modelData.branch)
                    }
                    SmallButton {
                        visible: !row.modelData.primary && row.modelData.branch.length > 0
                        danger: true
                        enabled: !worktreeModel.busy
                        // Uncommitted work needs a second click to discard.
                        label: panel.pendingRemove === row.modelData.branch ? qsTr("Discard changes and remove")
                                                                            : qsTr("Remove")
                        onClicked: {
                            if (row.modelData.dirty && panel.pendingRemove !== row.modelData.branch) {
                                panel.pendingRemove = row.modelData.branch
                                return
                            }
                            worktreeModel.remove(row.modelData.branch, row.modelData.dirty)
                            panel.pendingRemove = ""
                        }
                    }
                }
            }
        }
    }

    Row {
        id: footer
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        anchors.margins: 14
        visible: worktreeModel.repositoryRoot.length > 0
        SmallButton {
            label: qsTr("Prune stale entries")
            enabled: !worktreeModel.busy
            onClicked: worktreeModel.prune()
        }
    }
}
