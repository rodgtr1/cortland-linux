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

    // The most actionable agent state among panes in each worktree, and the
    // rows in the Mac's order: needs input, working, done, then changed over
    // clean, with the main checkout last.
    readonly property var rows: {
        automation.agentRows
        const priority = { ready: 0, working: 1, done: 2 }
        const out = worktreeModel.worktrees.map(w => {
            const states = win.paneStatesInside(w.path)
            let best = ""
            for (const s of states)
                if (priority[s] !== undefined && (best === "" || priority[s] < priority[best])) best = s
            return Object.assign({}, w, { agentState: best, hasPane: states.length > 0 })
        })
        const rank = r => priority[r.agentState] !== undefined ? priority[r.agentState] : r.dirty ? 4 : 5
        out.sort((a, b) => (a.primary - b.primary) || (rank(a) - rank(b))
                           || a.branch.localeCompare(b.branch, undefined, { sensitivity: "base" }))
        return out
    }
    function stateText(state) {
        return state === "ready" ? qsTr("needs input") : state === "working" ? qsTr("working")
             : state === "done" ? qsTr("done") : ""
    }
    function stateColor(state) {
        return state === "ready" ? appTheme.warning : state === "working" ? appTheme.accent : appTheme.success
    }
    function countsText(r) {
        const parts = []
        if (r.changed > 0) parts.push(r.changed === 1 ? qsTr("1 changed") : qsTr("%1 changed").arg(r.changed))
        if (r.conflicted > 0) parts.push(qsTr("%1 conflicted").arg(r.conflicted))
        return parts.join(" · ")
    }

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

        Column {
            visible: worktreeModel.message.length > 0
            width: parent.width
            spacing: 2
            Text {
                width: parent.width
                text: worktreeModel.message
                color: worktreeModel.messageKind === "ok" ? appTheme.palette(2)
                     : worktreeModel.messageKind === "error" ? appTheme.palette(1)
                     : appTheme.palette(3)
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
                font.bold: worktreeModel.messageKind.length > 0
                wrapMode: Text.WordWrap
            }
            Text {
                visible: worktreeModel.messageDetail.length > 0
                width: parent.width
                text: worktreeModel.messageDetail
                color: appTheme.foreground
                opacity: 0.55
                font.pixelSize: Math.round(10 * config.sidebarTextScale)
                font.family: "monospace"
                wrapMode: Text.WrapAnywhere
            }
            TapHandler { onTapped: worktreeModel.clearMessage() }
        }
        Row {
            visible: worktreeModel.busy
            spacing: 6
            BusyIndicator {
                running: worktreeModel.busy
                width: 14
                height: 14
                padding: 0
                anchors.verticalCenter: parent.verticalCenter
                Material.accent: appTheme.foreground
            }
            Text {
                text: worktreeModel.activity.length > 0 ? worktreeModel.activity : qsTr("Working…")
                color: appTheme.foreground
                opacity: 0.6
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
                anchors.verticalCenter: parent.verticalCenter
            }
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
        model: panel.rows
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
                        visible: row.modelData.agentState.length > 0
                        text: "● " + panel.stateText(row.modelData.agentState)
                        color: panel.stateColor(row.modelData.agentState)
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    }
                    Text {
                        visible: row.modelData.dirty
                        text: panel.countsText(row.modelData) || qsTr("uncommitted")
                        color: row.modelData.conflicted > 0 ? appTheme.error : appTheme.palette(3)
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
                    visible: rowHover.hovered
                    spacing: 6
                    SmallButton { label: qsTr("Open"); onClicked: win.openWorktree(row.modelData.path, "") }
                    // A worktree's diff is its uncommitted changes, as on the Mac.
                    SmallButton { label: qsTr("Diff"); onClicked: win.openChanges(row.modelData.path, {}) }
                    SmallButton {
                        visible: !row.modelData.primary && row.modelData.branch.length > 0
                        label: qsTr("Merge")
                        enabled: !worktreeModel.busy
                        onClicked: mergeDialog.ask(row.modelData.branch)
                    }
                    SmallButton {
                        visible: !row.modelData.primary && row.modelData.branch.length > 0
                        danger: true
                        enabled: !worktreeModel.busy
                        label: qsTr("Remove")
                        onClicked: removeDialog.ask(row.modelData)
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

    // Merge asks first, saying what it runs and when it refuses, as on the Mac.
    ThemedDialog {
        id: mergeDialog
        property string branch: ""
        readonly property string target: {
            const p = worktreeModel.worktrees.find(w => w.primary)
            return p && p.branch.length > 0 ? p.branch : "main"
        }
        function ask(b) { branch = b; open() }
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        title: qsTr("Merge '%1' into '%2'?").arg(branch).arg(target)
        Material.roundedScale: appTheme.radius
        implicitWidth: Math.min(480, parent ? parent.width - 80 : 480)
        standardButtons: Dialog.Ok | Dialog.Cancel
        onAboutToShow: standardButton(Dialog.Ok).text = qsTr("Merge")
        Label {
            width: mergeDialog.implicitWidth - mergeDialog.leftPadding - mergeDialog.rightPadding
            wrapMode: Text.WordWrap
            text: qsTr("This runs git merge %1 in the main checkout. It's refused if '%2' has uncommitted changes, and aborted (leaving '%2' clean) if the merge conflicts.")
                  .arg(mergeDialog.branch).arg(mergeDialog.target)
        }
        onAccepted: worktreeModel.merge(branch)
    }

    // Remove re-reads the worktree's status first (the row's is from the last
    // refresh) and names what would be lost; only a warned-about worktree is
    // forced, so git still refuses if files changed since.
    ThemedDialog {
        id: removeDialog
        property var row: null
        property string message: ""
        property bool force: false
        function ask(r) {
            row = r
            const check = worktreeModel.removeCheck(r.path, r.branch, r.hasPane)
            message = check.message
            force = check.force
            open()
        }
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        title: qsTr("Remove Worktree?")
        Material.roundedScale: appTheme.radius
        implicitWidth: Math.min(480, parent ? parent.width - 80 : 480)
        Label {
            width: removeDialog.implicitWidth - removeDialog.leftPadding - removeDialog.rightPadding
            wrapMode: Text.WordWrap
            text: removeDialog.message
        }
        standardButtons: Dialog.Ok | Dialog.Apply | Dialog.Cancel
        onAboutToShow: {
            standardButton(Dialog.Ok).text = qsTr("Remove Anyway")
            standardButton(Dialog.Apply).text = qsTr("Open Diff")
        }
        onApplied: { close(); win.openChanges(row.path, {}) }
        onAccepted: worktreeModel.remove(row.branch, force)
    }
}
