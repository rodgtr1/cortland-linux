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
    readonly property bool gitMissing: worktreeModel.gitMissingMessage.length > 0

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
        if ((r.ahead || 0) > 0) parts.push(r.ahead === 1 ? qsTr("1 commit ahead") : qsTr("%1 commits ahead").arg(r.ahead))
        if (r.changed > 0) parts.push(r.changed === 1 ? qsTr("1 uncommitted") : qsTr("%1 uncommitted").arg(r.changed))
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

    Text {
        visible: panel.gitMissing
        x: 14
        y: 12
        width: parent.width - 28
        text: worktreeModel.gitMissingMessage
        color: appTheme.overlay0
        font.pixelSize: Math.round(12 * config.sidebarTextScale)
        wrapMode: Text.WordWrap
    }

    Column {
        id: top
        visible: !panel.gitMissing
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
            Flow {
                width: parent.width
                spacing: 6
                SmallButton {
                    id: createButton
                    label: qsTr("Create")
                    primary: true
                    enabled: branchInput.text.trim().length > 0 && !worktreeModel.busy
                    onClicked: {
                        worktreeModel.create(branchInput.text, agentChoice.value, automation.sandboxAvailable && sandboxCheck.checked,
                                            !offlineCheck.checked)
                        branchInput.text = ""
                    }
                }
                Text {
                    height: createButton.implicitHeight
                    verticalAlignment: Text.AlignVCenter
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
                        height: createButton.implicitHeight
                        verticalAlignment: Text.AlignVCenter
                        text: modelData.label
                        color: agentChoice.value === modelData.id ? appTheme.accent : appTheme.foreground
                        opacity: agentChoice.value === modelData.id ? 1 : 0.6
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        font.underline: agentChoice.value === modelData.id
                        TapHandler { onTapped: agentChoice.value = modelData.id }
                    }
                }
            }
            // Real check boxes: Space toggles them, Tab reaches them.
            Flow {
                visible: automation.sandboxAvailable
                width: parent.width
                spacing: 2
                CheckBox {
                    id: sandboxCheck
                    checked: config.sandboxEnabled
                    padding: 0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    text: config.sandboxAutoApprove ? qsTr("Start sandboxed (Auto mode)") : qsTr("Start sandboxed")
                }
                CheckBox {
                    id: offlineCheck
                    enabled: sandboxCheck.checked
                    checked: !config.sandboxAllowNetwork
                    padding: 0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    text: qsTr("Offline")
                }
            }
        }

        Column {
            visible: worktreeModel.message.length > 0
            width: parent.width
            spacing: 2
            Timer {
                id: okDismissTimer
                interval: 5000
                repeat: false
                onTriggered: if (worktreeModel.messageKind === "ok") worktreeModel.clearMessage()
            }
            Connections {
                target: worktreeModel
                function onMessageChanged() {
                    if (worktreeModel.message.length > 0 && worktreeModel.messageKind === "ok") okDismissTimer.restart()
                    else okDismissTimer.stop()
                }
            }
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
            // After a merge, the usual next step.
            SmallButton {
                id: removeMergedButton
                property string branch: ""
                visible: branch.length > 0 && worktreeModel.messageKind === "ok"
                label: qsTr("Remove worktree '%1'").arg(branch)
                enabled: !worktreeModel.busy
                onClicked: {
                    const r = panel.rows.find(w => w.branch === branch)
                    branch = ""
                    if (r) removeDialog.ask(r)
                }
            }
            Connections {
                target: worktreeModel
                function onMergeSucceeded(branch, path) {
                    removeMergedButton.branch = branch
                    okDismissTimer.stop()  // leave the offer up until it's used or dismissed
                }
                function onMessageChanged() {
                    if (worktreeModel.messageKind !== "ok") removeMergedButton.branch = ""
                }
            }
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
        visible: !panel.gitMissing
        anchors.top: top.bottom
        anchors.topMargin: 12
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: footer.top
        clip: true
        spacing: 4
        model: panel.rows
        boundsBehavior: Flickable.StopAtBounds

        delegate: Rectangle {
            id: row
            required property var modelData
            required property int index
            width: ListView.view.width
            height: rowColumn.implicitHeight + 20
            color: rowHover.hovered ? Qt.lighter(appTheme.surface, 1.12) : "transparent"
            HoverHandler { id: rowHover }
            TapHandler { onDoubleTapped: win.openWorktree(row.modelData.path, "") }

            Rectangle {
                visible: row.index > 0
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.leftMargin: 14
                anchors.rightMargin: 14
                height: 1
                color: appTheme.surface0
                opacity: 0.7
            }

            Column {
                id: rowColumn
                x: 14
                y: 10
                width: parent.width - 28
                spacing: 5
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
                        visible: row.modelData.dirty || (row.modelData.ahead || 0) > 0 || !row.modelData.primary
                        text: panel.countsText(row.modelData) || (row.modelData.dirty ? qsTr("uncommitted") : qsTr("clean"))
                        color: row.modelData.conflicted > 0 ? appTheme.error
                             : row.modelData.dirty ? appTheme.palette(3)
                             : (row.modelData.ahead || 0) > 0 ? appTheme.accent : appTheme.overlay0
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
                Flow {
                    visible: rowHover.hovered
                    width: parent.width
                    spacing: 6
                    SmallButton { label: qsTr("Open"); onClicked: win.openWorktree(row.modelData.path, "") }
                    // A new tab whose shell and agents can only write inside this
                    // worktree (sandbox.h).
                    SmallButton {
                        visible: automation.sandboxAvailable
                        label: qsTr("Sandboxed")
                        onClicked: win.openWorktree(row.modelData.path, "", true, config.sandboxAllowNetwork)
                    }
                    // A worktree's diff is its uncommitted changes, as on the Mac.
                    SmallButton { label: qsTr("Diff"); onClicked: win.openChanges(row.modelData.path, {}) }
                    SmallButton {
                        visible: !row.modelData.primary && row.modelData.branch.length > 0
                        label: qsTr("Merge")
                        enabled: !worktreeModel.busy
                        onClicked: mergeDialog.ask(row.modelData)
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
        visible: !panel.gitMissing
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        anchors.margins: 14
        spacing: 6
        // The list isn't polled: worktrees added or removed outside Cortland
        // (git worktree add in a shell) show up on a refresh.
        SmallButton {
            label: qsTr("Refresh")
            enabled: !worktreeModel.busy
            onClicked: worktreeModel.refresh(panel.directory)
        }
        SmallButton {
            visible: worktreeModel.repositoryRoot.length > 0
            label: qsTr("Prune stale entries")
            enabled: !worktreeModel.busy
            onClicked: worktreeModel.prune()
        }
    }

    // Merge re-reads ahead commits and uncommitted files first so it never
    // claims success on "Already up to date" while uncommitted changes sit
    // behind in the worktree. When there are uncommitted changes, the dialog
    // lets you draft/enter a commit message and Stage All + Commit + Merge in
    // one step, or jump to the Git panel to stage selectively.
    ThemedDialog {
        id: mergeDialog
        property var row: null
        property string branch: ""
        property string message: ""
        property bool canMerge: true
        property bool hasUncommitted: false
        property bool checking: false
        property var files: []
        property bool moreFiles: false
        property string genError: ""
        readonly property bool willCommitAndMerge: hasUncommitted && mergeCommitField.text.trim().length > 0
        readonly property string target: {
            const p = worktreeModel.worktrees.find(w => w.primary)
            return p && p.branch.length > 0 ? p.branch : "HEAD"
        }
        // Opens at once and fills in when the status read (off the GUI
        // thread) comes back.
        function ask(r) {
            row = r
            branch = r.branch
            checking = true
            message = qsTr("Checking '%1'…").arg(r.branch)
            canMerge = false
            hasUncommitted = false
            files = []
            moreFiles = false
            genError = ""
            mergeCommitField.text = ""
            worktreeModel.checkMerge(r.path, r.branch, target)
            open()
        }
        function syncOkButton() {
            const ok = standardButton(Dialog.Ok)
            if (!ok) return
            ok.text = willCommitAndMerge ? qsTr("Stage all, commit, merge") : qsTr("Merge")
            ok.enabled = !checking && (canMerge || willCommitAndMerge)
            const apply = standardButton(Dialog.Apply)
            if (apply) apply.visible = hasUncommitted
        }
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        title: qsTr("Merge '%1' into '%2'?").arg(branch).arg(target)
        Material.roundedScale: appTheme.radius
        implicitWidth: Math.min(500, parent ? parent.width - 80 : 500)
        standardButtons: Dialog.Ok | Dialog.Apply | Dialog.Cancel
        onAboutToShow: {
            standardButton(Dialog.Apply).text = qsTr("Open Git Panel")
            syncOkButton()
        }
        onWillCommitAndMergeChanged: syncOkButton()
        onCheckingChanged: syncOkButton()
        Column {
            width: mergeDialog.implicitWidth - mergeDialog.leftPadding - mergeDialog.rightPadding
            spacing: 10
            Label {
                width: parent.width
                wrapMode: Text.WordWrap
                text: mergeDialog.message
            }
            Column {
                visible: mergeDialog.hasUncommitted
                width: parent.width
                spacing: 6
                // What "Stage all" would take, so nothing unexpected (an
                // untracked .env, build output) goes in unseen.
                Label {
                    width: parent.width
                    text: qsTr("Stage all would commit:")
                    opacity: 0.7
                    font.pixelSize: 11
                }
                Rectangle {
                    width: parent.width
                    height: Math.min(fileList.implicitHeight + 8, 140)
                    color: appTheme.mantle
                    radius: 4
                    clip: true
                    Flickable {
                        anchors.fill: parent
                        anchors.margins: 4
                        contentHeight: fileList.implicitHeight
                        boundsBehavior: Flickable.StopAtBounds
                        ScrollBar.vertical: ScrollBar {}
                        Label {
                            id: fileList
                            width: parent.width
                            font.family: "monospace"
                            font.pixelSize: 11
                            text: mergeDialog.files.join("\n") + (mergeDialog.moreFiles ? "\n…" : "")
                        }
                    }
                }
                Row {
                    width: parent.width
                    spacing: 6
                    TextField {
                        id: mergeCommitField
                        width: parent.width - (mergeGenButton.visible ? mergeGenButton.implicitWidth + 6 : 0)
                        placeholderText: qsTr("Commit message to stage all, commit & merge…")
                        onTextChanged: mergeDialog.syncOkButton()
                        onAccepted: if (mergeDialog.willCommitAndMerge) mergeDialog.accept()
                    }
                    SmallButton {
                        id: mergeGenButton
                        visible: config.commitMessageProvider !== "off"
                        anchors.verticalCenter: parent.verticalCenter
                        label: worktreeModel.generatingMessage ? qsTr("Drafting…") : qsTr("Generate")
                        enabled: !worktreeModel.generatingMessage && mergeDialog.row !== null
                        onClicked: {
                            mergeDialog.genError = ""
                            worktreeModel.generateCommitMessage(mergeDialog.row.path)
                        }
                    }
                }
                Label {
                    visible: mergeDialog.genError.length > 0
                    width: parent.width
                    wrapMode: Text.WordWrap
                    color: appTheme.error
                    font.pixelSize: 11
                    text: mergeDialog.genError
                }
            }
        }
        Connections {
            target: worktreeModel
            function onMergeChecked(check) {
                if (!mergeDialog.row || check.path !== mergeDialog.row.path || check.branch !== mergeDialog.branch) return
                mergeDialog.message = check.message
                mergeDialog.canMerge = check.canMerge
                mergeDialog.hasUncommitted = check.uncommitted > 0
                mergeDialog.files = check.files
                mergeDialog.moreFiles = check.moreFiles
                mergeDialog.checking = false
                mergeDialog.syncOkButton()
            }
            function onCommitMessageGenerated(path, msg, err) {
                if (!mergeDialog.visible || !mergeDialog.row || mergeDialog.row.path !== path) return
                if (msg.length > 0) {
                    mergeCommitField.text = msg
                    mergeCommitField.forceActiveFocus()
                } else if (err.length > 0) {
                    mergeDialog.genError = err
                }
            }
        }
        onApplied: {
            close()
            if (row) {
                win.openWorktree(row.path, "")
                win.showPanel("git")
            }
        }
        onAccepted: {
            if (checking) return
            if (willCommitAndMerge && row) worktreeModel.commitAndMerge(row.path, branch, mergeCommitField.text)
            else if (canMerge) worktreeModel.merge(branch)
        }
    }

    // Remove re-reads the worktree's status first (the row's is from the last
    // refresh) and names what would be lost; only a warned-about worktree is
    // forced, so git still refuses if files changed since.
    ThemedDialog {
        id: removeDialog
        property var row: null
        property string message: ""
        property bool force: false
        // Whether the message warns of something to lose: only then is the
        // button "Remove Anyway".
        property bool warn: false
        property bool checking: false
        readonly property string target: mergeDialog.target
        // Opens at once and fills in when the status read (off the GUI
        // thread) comes back; Remove waits for it.
        function ask(r) {
            row = r
            checking = true
            force = false
            warn = false
            message = qsTr("Checking '%1'…").arg(r.branch)
            worktreeModel.removeCheck(r.path, r.branch, r.hasPane, target)
            open()
            syncOkButton()
        }
        function syncOkButton() {
            const ok = standardButton(Dialog.Ok)
            if (!ok) return
            ok.enabled = !checking
            ok.text = warn ? qsTr("Remove Anyway") : qsTr("Remove")
        }
        Connections {
            target: worktreeModel
            function onRemoveChecked(check) {
                if (!removeDialog.row || check.path !== removeDialog.row.path || check.branch !== removeDialog.row.branch) return
                removeDialog.message = check.message
                removeDialog.force = check.force
                removeDialog.warn = check.warn
                removeDialog.checking = false
                removeDialog.syncOkButton()
            }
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
            standardButton(Dialog.Apply).text = qsTr("Open Diff")
            syncOkButton()
        }
        onApplied: { close(); win.openChanges(row.path, {}) }
        onAccepted: if (!checking) worktreeModel.remove(row.branch, force)
    }
}
