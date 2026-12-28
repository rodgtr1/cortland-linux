import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// The Changes panel: the repository's worktrees (one isolated checkout per
// branch, so parallel agents never share a working tree), and below them the
// selected one's branch, files, commits, checks and pull request, with the
// commit box and what finishes the branch. With only the main checkout the
// list hides.
//
// changesSelection says which worktree is selected and gitModel shows it:
// everything below the list is gitModel's repository. A dialog or menu keeps
// the worktree it was opened for, since the selection can move under it.
Item {
    id: panel
    // The focused pane and its directory, which the selection follows.
    property string paneId: ""
    property string directory: ""
    // Whether the panel is on screen; hidden, the models only mark themselves stale.
    property bool shown: false
    property bool formOpen: false
    // A file path to open in the person's editor.
    signal openFile(string path)
    // A changes pane on this repository, scrolled to `path`.
    signal showChanges(string root, string sourceKind, string defaultBranch, string path)

    readonly property bool gitMissing: gitModel.gitMissingMessage.length > 0
    readonly property string root: gitMissing ? "" : gitModel.repositoryRoot
    readonly property bool hasRepository: root.length > 0
    readonly property int small: Math.round(11 * config.sidebarTextScale)
    readonly property int normal: Math.round(12 * config.sidebarTextScale)

    // --- following the focused pane ----------------------------------------------------
    // Both together: a change of focus changes the pane and then its directory.
    function follow() { changesSelection.follow(paneId, directory) }
    onPaneIdChanged: Qt.callLater(follow)
    onDirectoryChanged: {
        Qt.callLater(follow)
        if (shown) worktreeModel.refresh(directory)
    }
    onShownChanged: {
        gitModel.panelVisible = shown
        prModel.panelVisible = shown
        if (shown) worktreeModel.refresh(directory)
    }
    Component.onCompleted: {
        follow()
        gitModel.panelVisible = shown
        prModel.panelVisible = shown
        if (shown) worktreeModel.refresh(directory)
    }
    function refresh() {
        gitModel.refresh()
        worktreeModel.refresh(directory)
        prModel.refresh()
    }
    function toggleForm() {
        formOpen = !formOpen
        if (formOpen) branchInput.forceActiveFocus()
    }

    // --- the worktrees -----------------------------------------------------------------
    // With the most actionable agent state among the panes in each, in the
    // Mac's order: needs input, working, done, then changed over clean, with
    // the main checkout last.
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
    readonly property var mainRow: mainOf(rows)
    // The selected one; null until the list has it.
    readonly property var row: rows.find(r => r.path === root) || null
    readonly property string target: targetOf(mainRow)
    // From a given list, for a handler that runs as `rows` changes, before
    // mainRow and target have caught up with it.
    function mainOf(list) { return list.find(r => r.primary) || null }
    function targetOf(main) { return main && main.branch.length > 0 ? main.branch : "HEAD" }
    // Merging and removing need a branch of its own.
    function canFinish(r) { return !!r && !r.primary && r.branch.length > 0 }
    // The proof card's Merge it: this panel's Merge dialog for the worktree
    // at `path`, once the list has it.
    property string pendingMerge: ""
    function askMerge(path) {
        const r = rows.find(w => w.path === path)
        if (canFinish(r)) {
            pendingMerge = ""
            mergeDialog.ask(r)
            return
        }
        pendingMerge = path
        worktreeModel.refresh(path)
    }
    onRowsChanged: {
        if (pendingMerge.length === 0) return
        const r = rows.find(w => w.path === pendingMerge)
        if (!canFinish(r)) return
        pendingMerge = ""
        mergeDialog.ask(r)
    }

    function rowName(r) { return r.branch.length > 0 ? r.branch : qsTr("(detached)") }
    // What to call the worktree at `path` in a message about it.
    function nameOf(path) {
        const r = rows.find(w => w.path === path)
        return r ? rowName(r) : path.split("/").pop()
    }
    function stateText(r) {
        return r.agentState === "ready" ? qsTr("needs you") : r.agentState === "working" ? qsTr("working")
             : r.agentState === "done" ? qsTr("done") : !r.dirty && changedCount(r) === 0 ? qsTr("clean") : ""
    }
    function stateColor(state) {
        return state === "ready" ? appTheme.warning : state === "working" ? appTheme.accent
             : state === "done" ? appTheme.success : appTheme.overlay0
    }
    // The selected worktree's files are watched; the others' counts are from
    // the last refresh.
    function changedCount(r) {
        return r.path === root && gitModel.branch.length > 0 ? gitModel.files.length : r.changed + r.conflicted
    }
    // "4 files · ↑2 · ✓ checks · #42", leaving out what isn't known.
    function detailText(r) {
        const parts = []
        if (r.primary) parts.push(qsTr("main checkout"))
        const n = changedCount(r)
        if (n > 0) parts.push(n === 1 ? qsTr("1 file") : qsTr("%1 files").arg(n))
        else if (r.dirty && r.path !== root) parts.push(qsTr("uncommitted"))
        if (r.conflicted > 0) parts.push(qsTr("%1 conflicted").arg(r.conflicted))
        if ((r.ahead || 0) > 0) parts.push("↑" + r.ahead)
        verifyModel.revision
        const vs = verifyModel.stateFor(r.path)
        if (vs.status === "running") parts.push(qsTr("● checks"))
        else if (vs.status === "done" && !vs.stale) parts.push((vs.failed || 0) > 0 ? qsTr("✗ checks") : qsTr("✓ checks"))
        const pr = prModel.known[r.path]
        if (pr && pr.branch === r.branch) parts.push("#" + pr.number)
        return parts.join(" · ")
    }
    function rowTip(r) {
        const lines = [rowName(r) + (r.primary ? "  (" + qsTr("main checkout") + ")" : ""),
                       r.head + "  " + r.path.replace(/^\/home\/[^/]+/, "~")]
        if ((r.ahead || 0) > 0)
            lines.push(r.ahead === 1 ? qsTr("1 commit ahead of %1").arg(target) : qsTr("%1 commits ahead of %2").arg(r.ahead).arg(target))
        lines.push(qsTr("Double-click to go to its pane"))
        return lines.join("\n")
    }
    // A click: the panel shows it, and so does this tab's changes pane.
    function selectRow(r) {
        changesSelection.select(r.path)
        win.retargetChanges(r.path)
    }

    // Commits, pulls and finished turns change the other rows' counts.
    Connections {
        target: gitModel
        function onOperationFinished(title, success) { if (success && panel.shown) worktreeModel.refresh("") }
    }
    Connections {
        target: turnTracker
        function onTurnFinishedWithChanges() { if (panel.shown) worktreeModel.refresh("") }
    }

    // --- the commit message, one draft per worktree ----------------------------------------
    property var drafts: ({})
    property string draftRoot: ""
    onRootChanged: {
        drafts[draftRoot] = commitField.text
        draftRoot = root
        commitField.text = drafts[root] || ""
        checksChoice = null
        if (root.length > 0) verifyModel.refresh(root)
    }
    function setDraft(root, text) {
        if (root === draftRoot) commitField.text = text
        else drafts[root] = text
    }
    function commitNow() {
        if (commitField.text.trim().length > 0 && gitModel.operation.length === 0)
            gitModel.commit(commitField.text)
    }
    Connections {
        target: gitModel
        function onCommitted(root) { panel.setDraft(root, "") }
        function onOperationFinished(title, success, output, root) {
            // A successful commit needs no sheet: the list empties and the box clears.
            if (success && title === qsTr("Commit")) return
            resultDialog.show(title, success, output, root)
        }
        // A verify.toml added, edited or committed changes what runs.
        function onChanged() { if (panel.root.length > 0) verifyModel.refresh(panel.root) }
    }

    // --- checks and the pull request, as their sections show them ----------------------
    readonly property var vs: { verifyModel.revision; return verifyModel.stateFor(root) }
    readonly property string checksStatus: vs.status || "off"
    // Closed, but for a failure or a question; a click on the header holds
    // until the next of those, or another worktree.
    readonly property bool checksNeedYou: (vs.failed || 0) > 0 || checksStatus === "untrusted" || checksStatus === "error"
    property var checksChoice: null
    readonly property bool checksOpen: checksChoice !== null ? checksChoice : checksNeedYou
    onChecksNeedYouChanged: checksChoice = null
    property bool prOpen: false
    property bool uncommittedOpen: true
    property bool committedOpen: false
    readonly property string prState: prModel.state
    // Checks and the send buttons only matter while the PR can still change.
    readonly property bool prActive: prState === "pullRequest" && prModel.prState !== "closed" && prModel.prState !== "merged"

    function statusColor(letter) {
        switch (letter) {
        case "M": return appTheme.warning
        case "A": return appTheme.success
        case "D": return appTheme.error
        case "R": case "C": return appTheme.accent
        case "U": return appTheme.palette(5)
        default: return appTheme.foreground
        }
    }

    component SmallButton: Rectangle {
        id: sb
        property string label
        property string tip
        property bool primary: false
        signal clicked()
        implicitWidth: sbText.implicitWidth + 16
        implicitHeight: Math.round(24 * config.sidebarTextScale)
        radius: Math.min(4, appTheme.radius)
        color: primary ? appTheme.accent : sbHover.hovered && enabled ? Qt.lighter(appTheme.background, 1.4) : appTheme.background
        border.color: primary ? "transparent" : appTheme.surface0
        opacity: enabled ? 1 : 0.5
        Text {
            id: sbText
            anchors.centerIn: parent
            width: Math.min(implicitWidth, sb.width - 8)
            elide: Text.ElideMiddle
            text: sb.label
            color: sb.primary ? appTheme.accentForeground : appTheme.foreground
            font.pixelSize: panel.small
        }
        HoverHandler { id: sbHover; cursorShape: sb.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor }
        // An exclusive grab, so a click isn't also one on the row behind.
        TapHandler { gesturePolicy: TapHandler.ReleaseWithinBounds; onTapped: if (sb.enabled) sb.clicked() }
        ToolTip.visible: sbHover.hovered && tip.length > 0
        ToolTip.delay: 600
        ToolTip.text: tip
    }

    // With a plain background, for the reason ThemedDialog gives.
    component PanelMenu: Menu {
        Material.roundedScale: appTheme.radius
        font.pixelSize: panel.normal
        // As wide as its longest item, which Material's fixed width cut off.
        width: {
            let w = 160
            for (let i = 0; i < count; ++i) w = Math.max(w, itemAt(i).implicitWidth)
            return Math.min(Math.ceil(w) + leftPadding + rightPadding, 360)
        }
        background: Rectangle {
            color: appTheme.surface
            radius: Math.min(6, appTheme.radius)
            border.color: appTheme.surface0
        }
    }

    component PanelMenuItem: MenuItem {
        implicitHeight: Math.round(30 * config.sidebarTextScale)
        topPadding: 0
        bottomPadding: 0
    }

    // A section's title with its disclosure triangle, and what's at its right.
    component SectionHeader: Item {
        id: sh
        property string title
        property bool open: false
        default property alias trailing: shTrailing.data
        signal toggled()
        height: Math.round(30 * config.sidebarTextScale)
        Rectangle { width: parent.width; height: 1; color: appTheme.surface0 }
        Item {
            id: shTap
            anchors.left: parent.left
            anchors.right: shTrailing.left
            height: parent.height
            HoverHandler { cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: sh.toggled() }
            Text {
                id: shArrow
                x: 10
                anchors.verticalCenter: parent.verticalCenter
                text: sh.open ? "▾" : "▸"
                color: appTheme.overlay0
                font.pixelSize: panel.normal
            }
            Text {
                anchors.left: shArrow.right
                anchors.leftMargin: 6
                anchors.right: parent.right
                anchors.rightMargin: 6
                anchors.verticalCenter: parent.verticalCenter
                text: sh.title
                elide: Text.ElideRight
                color: appTheme.foreground
                font.pixelSize: panel.small
                font.weight: Font.DemiBold
            }
        }
        Row {
            id: shTrailing
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4
        }
    }

    // Status letter, file name, and its directory in muted text.
    component FileRow: Rectangle {
        id: fr
        required property var file
        property bool selected: false
        default property alias trailing: trailingSlot.data
        signal clicked()
        signal menuRequested(real x, real y)
        height: Math.round(24 * config.sidebarTextScale)
        color: selected ? appTheme.surface0 : frHover.hovered ? Qt.lighter(appTheme.mantle, 1.25) : "transparent"
        HoverHandler { id: frHover }
        TapHandler { acceptedButtons: Qt.LeftButton; onTapped: fr.clicked() }
        TapHandler {
            acceptedButtons: Qt.RightButton
            onTapped: (point) => fr.menuRequested(point.position.x, point.position.y)
        }
        ToolTip.visible: frHover.hovered
        ToolTip.delay: 800
        ToolTip.text: fr.file.statusName + ": " + fr.file.path
                      + (fr.file.originalPath ? "\n" + qsTr("from %1").arg(fr.file.originalPath) : "")

        Text {
            id: letter
            x: 0
            width: 30
            anchors.verticalCenter: parent.verticalCenter
            horizontalAlignment: Text.AlignHCenter
            text: fr.file.status
            color: panel.statusColor(fr.file.status)
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }
        Text {
            anchors.left: letter.right
            anchors.leftMargin: 2
            anchors.right: trailingSlot.left
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            textFormat: Text.StyledText
            elide: Text.ElideRight
            // The directory truncates first; the name is never cut while it fits.
            text: fr.file.fileName.replace(/&/g, "&amp;").replace(/</g, "&lt;")
                  + (fr.file.directory.length > 0
                     ? "&nbsp;&nbsp;<font color='" + appTheme.overlay0 + "' size='1'>"
                       + fr.file.directory.replace(/&/g, "&amp;").replace(/</g, "&lt;") + "</font>"
                     : "")
            color: appTheme.foreground
            font.pixelSize: Math.round(13 * config.sidebarTextScale)
        }
        Row {
            id: trailingSlot
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
        }
    }

    Text {
        visible: panel.gitMissing || !panel.hasRepository
        x: 12
        y: 12
        width: parent.width - 24
        text: panel.gitMissing ? gitModel.gitMissingMessage
              : gitModel.refusal.length > 0 ? gitModel.refusal
              : qsTr("The focused pane isn't in a git repository.")
        color: appTheme.overlay0
        font.pixelSize: panel.normal
        wrapMode: Text.WordWrap
    }

    Column {
        id: top
        visible: panel.hasRepository
        width: parent.width
        height: visible ? implicitHeight : 0

        // A new worktree, optionally with an agent started in it.
        Column {
            visible: panel.formOpen
            x: 12
            width: parent.width - 24
            topPadding: 10
            bottomPadding: 10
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
                    onAccepted: if (createButton.enabled) createButton.clicked()
                    Keys.onEscapePressed: panel.formOpen = false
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
                        panel.formOpen = false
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
                    model: [{ id: "", label: qsTr("a shell") }, { id: "claude", label: "claude" }, { id: "codex", label: "codex" }, { id: "pi", label: "pi" }]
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
            visible: worktreeModel.message.length > 0 || busyRow.visible
            x: 12
            width: parent.width - 24
            topPadding: 8
            bottomPadding: 8
            spacing: 4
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
                    property string path: ""
                    visible: branch.length > 0 && worktreeModel.messageKind === "ok"
                    label: qsTr("Remove worktree '%1'").arg(branch)
                    enabled: !worktreeModel.busy
                    onClicked: {
                        const r = panel.rows.find(w => w.branch === branch && w.path === path)
                        branch = ""
                        if (r) removeDialog.ask(r)
                    }
                }
                Connections {
                    target: worktreeModel
                    function onMergeSucceeded(branch, path) {
                        removeMergedButton.path = path
                        removeMergedButton.branch = branch
                        okDismissTimer.stop()  // leave the offer up until it's used or dismissed
                    }
                    function onMessageChanged() {
                        if (worktreeModel.messageKind !== "ok") removeMergedButton.branch = ""
                    }
                }
            }
            // Commands only: reading the list is quick, and happens all the time.
            Row {
                id: busyRow
                visible: worktreeModel.busy && worktreeModel.activity.length > 0
                spacing: 6
                BusyIndicator {
                    running: parent.visible
                    width: 14
                    height: 14
                    padding: 0
                    anchors.verticalCenter: parent.verticalCenter
                    Material.accent: appTheme.foreground
                }
                Text {
                    text: worktreeModel.activity
                    color: appTheme.foreground
                    opacity: 0.6
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
        }

        // The rows are named after their branches; this says what they are.
        Text {
            visible: list.visible
            x: 12
            topPadding: 8
            bottomPadding: 2
            text: qsTr("WORKTREES")
            color: appTheme.overlay0
            font.pixelSize: Math.round(10 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }
        ListView {
            id: list
            visible: panel.rows.length > 1
            width: parent.width
            height: visible ? Math.min(contentHeight, Math.max(90, panel.height * 0.35)) : 0
            clip: true
            model: panel.rows
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
            delegate: Rectangle {
                id: wtRow
                required property var modelData
                readonly property bool selected: modelData.path === panel.root
                readonly property string detail: panel.detailText(modelData)
                width: ListView.view.width
                height: wtColumn.implicitHeight + 12
                color: selected ? appTheme.surface0 : wtHover.hovered ? Qt.lighter(appTheme.mantle, 1.25) : "transparent"
                HoverHandler { id: wtHover }
                TapHandler {
                    acceptedButtons: Qt.LeftButton
                    onTapped: panel.selectRow(wtRow.modelData)
                    onDoubleTapped: win.openWorktree(wtRow.modelData.path, "")
                }
                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: (point) => worktreeMenu.show(wtRow.modelData, wtRow, point.position.x, point.position.y)
                }
                // Beside the panel: above the row it would cover the others.
                ToolTip {
                    x: wtRow.width + 4
                    y: 0
                    visible: wtHover.hovered
                    delay: 800
                    text: panel.rowTip(wtRow.modelData)
                }

                Rectangle { visible: wtRow.selected; width: 3; height: parent.height; color: appTheme.accent }
                Column {
                    id: wtColumn
                    x: 12
                    y: 6
                    width: parent.width - 24
                    spacing: 2
                    Item {
                        width: parent.width
                        height: wtName.implicitHeight
                        Text {
                            id: wtDot
                            width: 14
                            anchors.verticalCenter: parent.verticalCenter
                            text: wtRow.modelData.agentState.length > 0 || panel.changedCount(wtRow.modelData) > 0 ? "●" : "○"
                            color: wtRow.modelData.conflicted > 0 ? appTheme.error : panel.stateColor(wtRow.modelData.agentState)
                            font.pixelSize: panel.small
                        }
                        Text {
                            id: wtName
                            anchors.left: wtDot.right
                            anchors.right: wtState.left
                            anchors.rightMargin: 6
                            text: panel.rowName(wtRow.modelData)
                            elide: Text.ElideMiddle
                            color: appTheme.foreground
                            font.pixelSize: panel.normal
                            font.weight: Font.Medium
                        }
                        Text {
                            id: wtState
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: panel.stateText(wtRow.modelData)
                            color: panel.stateColor(wtRow.modelData.agentState)
                            font.pixelSize: panel.small
                        }
                    }
                    Text {
                        visible: text.length > 0
                        x: 14
                        width: parent.width - 14
                        text: wtRow.detail
                        elide: Text.ElideRight
                        color: wtRow.modelData.conflicted > 0 ? appTheme.error : appTheme.overlay0
                        font.pixelSize: panel.small
                    }
                }
            }
        }
    }

    PanelMenu {
        id: worktreeMenu
        property var row: null
        // From the ⋯ button, with what's for the files shown below it.
        property bool withFiles: false
        function show(r, item, x, y, files) {
            row = r
            withFiles = files === true
            popup(item, x, y)
        }
        PanelMenuItem {
            text: qsTr("Go to Its Pane")
            onTriggered: win.openWorktree(worktreeMenu.row.path, "")
        }
        // A new tab whose shell and agents can only write inside this
        // worktree (sandbox.h).
        PanelMenuItem {
            visible: automation.sandboxAvailable
            height: visible ? implicitHeight : 0
            text: qsTr("Open in a Sandboxed Tab")
            onTriggered: win.openWorktree(worktreeMenu.row.path, "", true, config.sandboxAllowNetwork)
        }
        PanelMenuItem {
            text: qsTr("Show All Changes")
            onTriggered: win.openChanges(worktreeMenu.row.path, {})
        }
        // Only while the panel still shows the worktree the menu is for.
        PanelMenuItem {
            visible: worktreeMenu.withFiles
            height: visible ? implicitHeight : 0
            enabled: !gitModel.clean && worktreeMenu.row !== null && worktreeMenu.row.path === panel.root
            text: qsTr("Stage All")
            onTriggered: gitModel.stageAll()
        }
        PanelMenuItem {
            visible: worktreeMenu.withFiles
            height: visible ? implicitHeight : 0
            enabled: gitModel.stagedCount > 0 && worktreeMenu.row !== null && worktreeMenu.row.path === panel.root
            text: qsTr("Unstage All")
            onTriggered: gitModel.unstageAll()
        }
        MenuSeparator {}
        PanelMenuItem {
            visible: panel.canFinish(worktreeMenu.row)
            height: visible ? implicitHeight : 0
            enabled: !worktreeModel.busy
            text: qsTr("Merge into %1…").arg(panel.target)
            onTriggered: mergeDialog.ask(worktreeMenu.row)
        }
        PanelMenuItem {
            visible: panel.canFinish(worktreeMenu.row)
            height: visible ? implicitHeight : 0
            enabled: !worktreeModel.busy
            text: qsTr("Remove Worktree…")
            onTriggered: removeDialog.ask(worktreeMenu.row)
        }
        PanelMenuItem {
            enabled: !worktreeModel.busy
            text: qsTr("Prune Stale Worktrees")
            onTriggered: worktreeModel.prune()
        }
    }

    // --- the selected worktree: branch, Pull, Push ---------------------------------------
    Rectangle {
        id: header
        visible: panel.hasRepository
        anchors.top: top.bottom
        width: parent.width
        height: visible ? Math.round(36 * config.sidebarTextScale) + (errorText.visible ? errorText.implicitHeight + 6 : 0) : 0
        color: appTheme.crust
        Rectangle { visible: list.visible; width: parent.width; height: 1; color: appTheme.surface0 }

        Text {
            id: branchText
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.right: syncButtons.left
            anchors.rightMargin: 6
            anchors.verticalCenter: syncButtons.verticalCenter
            readonly property string name: gitModel.branch.length > 0 ? gitModel.branch
                                           : gitModel.loading ? (panel.row ? panel.row.branch : "") : qsTr("unknown")
            text: name + (panel.canFinish(panel.row) ? " → " + panel.target : "")
            color: appTheme.accent
            font.pixelSize: Math.round(13 * config.sidebarTextScale)
            font.weight: Font.DemiBold
            elide: Text.ElideMiddle
            HoverHandler { id: branchHover }
            ToolTip.visible: branchHover.hovered
            ToolTip.delay: 600
            ToolTip.text: panel.root.replace(/^\/home\/[^/]+/, "~")
                          + (gitModel.upstream.length > 0
                             ? "\n" + qsTr("%1 to push, %2 to pull from %3").arg(gitModel.ahead).arg(gitModel.behind).arg(gitModel.upstream)
                             : "")
        }
        Row {
            id: syncButtons
            anchors.right: parent.right
            anchors.rightMargin: 10
            y: Math.round((36 * config.sidebarTextScale - height) / 2)
            spacing: 4
            SmallButton {
                label: gitModel.operation === "pull" ? qsTr("Pulling…")
                       : gitModel.behind > 0 ? qsTr("Pull %1").arg(gitModel.behind) : qsTr("Pull")
                enabled: gitModel.operation.length === 0
                onClicked: gitModel.pull()
            }
            SmallButton {
                label: gitModel.operation === "push" ? qsTr("Pushing…")
                       : gitModel.ahead > 0 ? qsTr("Push %1").arg(gitModel.ahead) : qsTr("Push")
                enabled: gitModel.operation.length === 0
                onClicked: gitModel.push()
            }
            SmallButton {
                id: moreButton
                label: "⋯"
                implicitWidth: implicitHeight
                tip: qsTr("More")
                onClicked: worktreeMenu.show(panel.row || { path: panel.root, branch: gitModel.branch, primary: true, hasPane: true },
                                             moreButton, 0, moreButton.height, true)
            }
        }
        Text {
            id: errorText
            visible: gitModel.error.length > 0
            x: 12
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 6
            width: parent.width - 24
            elide: Text.ElideRight
            text: gitModel.error
            color: appTheme.error
            font.pixelSize: panel.small
            HoverHandler { id: errorHover }
            ToolTip.visible: errorHover.hovered
            ToolTip.text: gitModel.error
        }
    }

    // --- its sections --------------------------------------------------------------------
    // One list, so it scrolls as a whole and thousands of files stay cheap.
    ListView {
        id: body
        visible: panel.hasRepository
        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: committedArea.top
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
        activeFocusOnTab: true
        // By path, not index: a refresh resets the list and its currentIndex.
        property string selectedPath: ""

        readonly property var items: {
            const out = [{ kind: "uncommitted" }]
            if (panel.uncommittedOpen) {
                if (gitModel.filterNote.length > 0) out.push({ kind: "note", text: gitModel.filterNote })
                for (const f of gitModel.files) out.push({ kind: "file", file: f })
                if (gitModel.clean) out.push({ kind: "clean" })
            }
            return out
        }
        // A refresh that changed nothing leaves the rows alone, and one that
        // did keeps the scroll position, within the same worktree.
        property string itemsKey: ""
        property string itemsRoot: ""
        function load() {
            const key = JSON.stringify(items)
            if (key === itemsKey && itemsRoot === panel.root) return
            const y = itemsRoot === panel.root ? contentY - originY : 0
            itemsKey = key
            itemsRoot = panel.root
            model = items
            forceLayout()
            contentY = originY + Math.max(0, Math.min(y, contentHeight - height))
        }
        onItemsChanged: load()
        Component.onCompleted: load()

        // Up and Down move the selection; Enter shows its changes, as on the
        // Mac; Space stages or unstages it.
        function selectedIndex() {
            for (let i = 0; i < gitModel.files.length; ++i)
                if (gitModel.files[i].path === selectedPath) return i
            return -1
        }
        function step(delta) {
            const n = gitModel.files.length
            if (n === 0 || !panel.uncommittedOpen) return
            const i = Math.max(0, Math.min(n - 1, selectedIndex() + delta))
            selectedPath = gitModel.files[i].path
            positionViewAtIndex(i + (gitModel.filterNote.length > 0 ? 2 : 1), ListView.Contain)
        }
        Keys.onPressed: (event) => {
            const i = panel.uncommittedOpen ? selectedIndex() : -1
            const f = i >= 0 ? gitModel.files[i] : null
            switch (event.key) {
            case Qt.Key_Down: step(1); break
            case Qt.Key_Up: step(-1); break
            case Qt.Key_Return:
            case Qt.Key_Enter:
                if (f) panel.showChanges(gitModel.repositoryRoot, "uncommitted", "", f.path)
                break
            case Qt.Key_Space:
                if (f) { if (f.staged) gitModel.unstage(f.path); else gitModel.stage(f.path) }
                break
            default:
                return
            }
            event.accepted = true
        }

        delegate: Loader {
            id: cell
            required property var modelData
            readonly property var file: modelData.file || null
            width: ListView.view.width
            sourceComponent: modelData.kind === "file" ? fileCell
                             : modelData.kind === "uncommitted" ? uncommittedCell
                             : modelData.kind === "note" ? noteCell : cleanCell

            Component {
                id: uncommittedCell
                SectionHeader {
                    title: gitModel.files.length > 0 ? qsTr("Uncommitted %1").arg(gitModel.files.length) : qsTr("Uncommitted")
                    open: panel.uncommittedOpen
                    onToggled: panel.uncommittedOpen = !panel.uncommittedOpen
                    // The one that's useful; the ⋯ menu has both.
                    SmallButton {
                        readonly property bool unstage: gitModel.stagedCount === gitModel.files.length
                        implicitHeight: Math.round(20 * config.sidebarTextScale)
                        visible: !gitModel.clean
                        label: unstage ? qsTr("Unstage all") : qsTr("Stage all")
                        onClicked: unstage ? gitModel.unstageAll() : gitModel.stageAll()
                    }
                }
            }
            Component {
                id: noteCell
                Text {
                    objectName: "filterNote"
                    leftPadding: 30
                    rightPadding: 12
                    bottomPadding: 8
                    wrapMode: Text.Wrap
                    text: cell.modelData.text
                    textFormat: Text.PlainText
                    color: appTheme.overlay0
                    font.pixelSize: panel.small
                }
            }
            Component {
                id: cleanCell
                Text {
                    leftPadding: 30
                    bottomPadding: 8
                    text: gitModel.loading && gitModel.branch.length === 0 ? qsTr("Loading…") : qsTr("Nothing to commit")
                    color: appTheme.overlay0
                    font.pixelSize: panel.normal
                }
            }
            Component {
                id: fileCell
                FileRow {
                    id: fileRow
                    file: cell.file
                    selected: body.selectedPath === file.path
                    onClicked: {
                        body.selectedPath = file.path
                        body.forceActiveFocus()
                        panel.showChanges(gitModel.repositoryRoot, "uncommitted", "", file.path)
                    }
                    onMenuRequested: (x, y) => {
                        body.selectedPath = file.path
                        fileMenu.file = file
                        fileMenu.root = gitModel.repositoryRoot
                        fileMenu.popup(fileRow, x, y)
                    }
                    SmallButton {
                        implicitWidth: Math.round(24 * config.sidebarTextScale)
                        implicitHeight: Math.round(20 * config.sidebarTextScale)
                        label: fileRow.file.staged ? "✓" : "+"
                        tip: fileRow.file.staged ? qsTr("Unstage") : qsTr("Stage")
                        onClicked: fileRow.file.staged ? gitModel.unstage(fileRow.file.path) : gitModel.stage(fileRow.file.path)
                    }
                }
            }
        }

        footer: Column {
            width: body.width

            // --- the project's checks (verify.h) ---
            // The same results as the changes pane's Checks row, and Run checks.
            // Hidden when the repository has nothing to run.
            Column {
                visible: panel.hasRepository && panel.checksStatus !== "off"
                width: parent.width
                SectionHeader {
                    width: parent.width
                    title: qsTr("Checks")
                    open: panel.checksOpen
                    onToggled: panel.checksChoice = !panel.checksOpen
                    CheckSummary {
                        id: checksSummary
                        vs: panel.vs
                        fontSize: panel.small
                    }
                    Text {
                        visible: !checksSummary.hasResults
                        text: panel.checksStatus === "idle" ? (panel.vs.elsewhere ? qsTr("not run here") : qsTr("not run yet"))
                              : panel.checksStatus === "checking" ? qsTr("checking…")
                              : panel.checksStatus === "untrusted" ? qsTr("needs your OK")
                              : panel.checksStatus === "declined" ? qsTr("off")
                              : panel.checksStatus === "running" ? qsTr("running…") : qsTr("can't run")
                        color: panel.checksStatus === "error" || panel.checksStatus === "unavailable" ? appTheme.error
                               : panel.checksStatus === "untrusted" ? appTheme.warning : appTheme.overlay0
                        font.pixelSize: panel.small
                    }
                }
                Column {
                    visible: panel.checksOpen
                    x: 12
                    width: parent.width - 24
                    bottomPadding: 10
                    spacing: 4
                    Flow {
                        visible: checksSummary.hasResults
                        width: parent.width
                        spacing: 4
                        Repeater {
                            model: checksSummary.hasResults ? panel.vs.checks : []
                            delegate: CheckPill {
                                required property var modelData
                                check: modelData
                                interactive: false
                                fontSize: panel.small
                                opacity: panel.vs.stale ? 0.7 : 1
                                tip: modelData.command + "\n" + qsTr("The changes pane shows its output.")
                            }
                        }
                    }
                    Text {
                        visible: !checksSummary.hasResults && text.length > 0
                        width: parent.width
                        wrapMode: Text.WordWrap
                        text: panel.checksStatus === "checking" ? qsTr("Checking where .cortland/verify.toml came from…")
                              : panel.checksStatus === "untrusted" ? qsTr("Waiting for your OK to run .cortland/verify.toml")
                              : panel.checksStatus === "declined" ? qsTr("Checks off for this repo")
                              : (panel.vs.reason || "")
                        color: panel.checksStatus === "error" || panel.checksStatus === "unavailable" ? appTheme.error
                                                                                                      : appTheme.overlay0
                        font.pixelSize: panel.small
                    }
                    Text {
                        visible: (panel.vs.note || "").length > 0
                        width: parent.width
                        wrapMode: Text.WordWrap
                        text: panel.vs.note || ""
                        color: appTheme.overlay0
                        font.pixelSize: panel.small
                    }
                    // What the button runs; the results name them once it has.
                    Text {
                        visible: panel.checksStatus === "idle" && text.length > 0
                        width: parent.width
                        wrapMode: Text.WordWrap
                        text: (panel.vs.runs || []).join(" · ")
                        color: appTheme.overlay0
                        font.pixelSize: panel.small
                    }
                    SmallButton {
                        visible: panel.checksStatus === "untrusted" || panel.checksStatus === "declined"
                        width: parent.width
                        label: panel.checksStatus === "declined" ? qsTr("Change…") : qsTr("Review…")
                        onClicked: verifyModel.review(panel.root)
                    }
                    SmallButton {
                        visible: panel.checksStatus === "idle" || panel.checksStatus === "done"
                                 || panel.checksStatus === "running" || panel.checksStatus === "unavailable"
                        width: parent.width
                        label: panel.checksStatus === "running" ? qsTr("Running…") : qsTr("Run checks")
                        enabled: panel.checksStatus !== "running"
                        onClicked: verifyModel.run(panel.root)
                    }
                    // Where they're defined, to read or change them.
                    Text {
                        // Its results here are only Run checks'.
                        visible: panel.vs.elsewhere === true
                        width: parent.width
                        wrapMode: Text.WordWrap
                        text: qsTr("Only checks you run show here. The queue worker's own are on its row in Agents.")
                        color: appTheme.overlay0
                        font.pixelSize: panel.small
                    }
                    Text {
                        readonly property string path: panel.vs.source === "config" ? config.path : (panel.vs.file || "")
                        visible: (panel.vs.source || "").length > 0
                        width: Math.min(implicitWidth, parent.width)
                        elide: Text.ElideRight
                        text: panel.vs.source === "config" ? qsTr("From config.toml")
                              : panel.vs.inherited ? qsTr("From verify.toml in the main checkout")
                                                   : qsTr("From .cortland/verify.toml")
                        color: sourceHover.hovered ? appTheme.foreground : appTheme.overlay0
                        font.pixelSize: panel.small
                        font.underline: sourceHover.hovered
                        HoverHandler { id: sourceHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler { onTapped: panel.openFile(parent.path) }
                        ToolTip.visible: sourceHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Open %1").arg(path)
                    }
                }
            }

            // --- pull request (gh) ---
            // Nothing for a repository gh can't serve (not on GitHub, the default
            // branch, a remote workspace); a hint when gh is missing or logged
            // out; else Open PR, or the PR with its checks and review state.
            Column {
                visible: panel.hasRepository
                         && (panel.prState === "missing" || panel.prState === "unauthenticated" || panel.prState === "none"
                             || panel.prState === "pullRequest" || panel.prState === "error")
                width: parent.width
                SectionHeader {
                    width: parent.width
                    title: panel.prState === "pullRequest" ? qsTr("PR #%1").arg(prModel.number) : qsTr("Pull request")
                    open: panel.prOpen
                    onToggled: panel.prOpen = !panel.prOpen
                    SmallButton {
                        visible: panel.prState === "none"
                        implicitHeight: Math.round(20 * config.sidebarTextScale)
                        label: prModel.operation === "create" ? qsTr("Opening PR…") : qsTr("Open PR…")
                        enabled: prModel.operation.length === 0
                        onClicked: prDialog.ask()
                    }
                    Text {
                        visible: text.length > 0
                        readonly property bool ci: panel.prActive && prModel.checks.length > 0
                        text: panel.prState === "error" ? qsTr("error")
                              : prModel.hint.length > 0 ? qsTr("needs gh")
                              : panel.prState !== "pullRequest" ? ""
                              : prModel.prState === "merged" ? qsTr("Merged")
                              : prModel.prState === "closed" ? qsTr("Closed")
                              : ci && prModel.failed > 0 ? qsTr("✗ CI failed")
                              : ci && prModel.pending > 0 ? qsTr("● CI running")
                              : ci && prModel.passed > 0 ? qsTr("✓ CI passed")
                              : prModel.prState === "draft" ? qsTr("Draft") : qsTr("Open")
                        color: panel.prState === "error" || prModel.prState === "closed" ? appTheme.error
                               : prModel.prState === "merged" ? appTheme.palette(5)
                               : ci && prModel.failed > 0 ? appTheme.error
                               : ci && prModel.pending > 0 ? appTheme.warning
                               : ci && prModel.passed > 0 ? appTheme.success : appTheme.overlay0
                        font.pixelSize: panel.small
                    }
                }
                Column {
                    visible: panel.prOpen
                    x: 12
                    width: parent.width - 24
                    bottomPadding: 10
                    spacing: 4
                    // gh missing or logged out: the one line that says what to do.
                    Text {
                        visible: prModel.hint.length > 0
                        width: parent.width
                        wrapMode: Text.WordWrap
                        text: prModel.hint
                        color: appTheme.overlay0
                        font.pixelSize: Math.round(12 * config.sidebarTextScale)
                    }
                    Text {
                        visible: panel.prState === "error"
                        width: parent.width
                        elide: Text.ElideRight
                        text: prModel.error
                        color: appTheme.error
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        HoverHandler { id: prErrorHover }
                        ToolTip.visible: prErrorHover.hovered
                        ToolTip.text: prModel.error
                    }
                    Text {
                        visible: panel.prState === "none"
                        width: parent.width
                        wrapMode: Text.WordWrap
                        text: qsTr("No pull request for this branch yet.")
                        color: appTheme.overlay0
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    }
                    // #N title: opens the PR in the browser.
                    Text {
                        visible: panel.prState === "pullRequest"
                        width: parent.width
                        elide: Text.ElideRight
                        text: "#" + prModel.number + " " + prModel.title
                        color: prTitleHover.hovered ? appTheme.accent : appTheme.foreground
                        font.pixelSize: Math.round(13 * config.sidebarTextScale)
                        font.underline: prTitleHover.hovered
                        HoverHandler { id: prTitleHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler { onTapped: prModel.openInBrowser() }
                        ToolTip.visible: prTitleHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Open in browser: %1").arg(prModel.url)
                    }
                    // State · checks · review decision.
                    Row {
                        visible: panel.prState === "pullRequest"
                        spacing: 8
                        Text {
                            text: prModel.prState === "draft" ? qsTr("Draft")
                                  : prModel.prState === "merged" ? qsTr("Merged")
                                  : prModel.prState === "closed" ? qsTr("Closed") : qsTr("Open")
                            color: prModel.prState === "merged" ? appTheme.palette(5)
                                   : prModel.prState === "closed" ? appTheme.error
                                   : prModel.prState === "draft" ? appTheme.overlay0 : appTheme.success
                            font.pixelSize: Math.round(11 * config.sidebarTextScale)
                            font.weight: Font.DemiBold
                        }
                        Text {
                            id: checksText
                            visible: panel.prActive && prModel.checks.length > 0
                            textFormat: Text.StyledText
                            text: (prModel.passed > 0 ? "<font color='" + appTheme.success + "'>✓ " + prModel.passed + "</font>  " : "")
                                  + (prModel.failed > 0 ? "<font color='" + appTheme.error + "'>✗ " + prModel.failed + "</font>  " : "")
                                  + (prModel.pending > 0 ? "<font color='" + appTheme.warning + "'>● " + prModel.pending + "</font>" : "")
                            font.pixelSize: Math.round(11 * config.sidebarTextScale)
                            HoverHandler { id: checksHover }
                            ToolTip.visible: checksHover.hovered
                            ToolTip.text: qsTr("✓ passed   ✗ failed   ● running") + "\n\n" + prModel.checks.map(c => (c.state === "passed" ? "✓ " : c.state === "failed" ? "✗ "
                                                                  : c.state === "pending" ? "● " : "– ") + c.name).join("\n")
                        }
                        Text {
                            visible: panel.prActive && prModel.checks.length === 0
                            text: qsTr("No checks")
                            color: appTheme.overlay0
                            font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        }
                        Text {
                            visible: panel.prActive && prModel.reviewDecision.length > 0
                            text: prModel.reviewDecision === "APPROVED" ? qsTr("Approved")
                                  : prModel.reviewDecision === "CHANGES_REQUESTED" ? qsTr("Changes requested")
                                  : qsTr("Review required")
                            color: prModel.reviewDecision === "APPROVED" ? appTheme.success
                                   : prModel.reviewDecision === "CHANGES_REQUESTED" ? appTheme.error : appTheme.overlay0
                            font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        }
                    }
                    SmallButton {
                        visible: panel.prActive && prModel.failed > 0
                        width: parent.width
                        label: prModel.operation === "failures" ? qsTr("Fetching logs…") : qsTr("Send failures to agent")
                        enabled: prModel.operation.length === 0
                        onClicked: prModel.sendFailuresToAgent()
                    }
                    SmallButton {
                        visible: panel.prActive
                        width: parent.width
                        label: prModel.operation === "reviews" ? qsTr("Fetching comments…") : qsTr("Send review comments to agent")
                        enabled: prModel.operation.length === 0
                        onClicked: prModel.sendReviewCommentsToAgent()
                    }
                }
            }

            // Where the CI failures or review comments went.
            Text {
                id: handoffNote
                visible: text.length > 0
                x: 12
                width: parent.width - 24
                bottomPadding: 8
                wrapMode: Text.WordWrap
                color: appTheme.overlay0
                font.pixelSize: panel.small
                Timer { id: handoffClear; interval: 8000; onTriggered: handoffNote.text = "" }
                Connections {
                    target: prModel
                    function onHandedOff(note, root) {
                        handoffNote.text = root === panel.root ? note : panel.nameOf(root) + ": " + note
                        handoffClear.restart()
                    }
                }
            }
        }
    }

    PullRequestDialog { id: prDialog }

    PanelMenu {
        id: fileMenu
        property var file: null
        // The worktree it was opened on.
        property string root: ""
        PanelMenuItem {
            text: qsTr("Show Changes")
            enabled: fileMenu.file !== null
            onTriggered: panel.showChanges(fileMenu.root, "uncommitted", "", fileMenu.file.path)
        }
        PanelMenuItem {
            text: qsTr("Open in Editor")
            enabled: fileMenu.file !== null && !fileMenu.file.isDirectory && fileMenu.file.status !== "D"
            onTriggered: panel.openFile(fileMenu.root + "/" + fileMenu.file.path)
        }
        MenuSeparator {}
        PanelMenuItem {
            text: qsTr("Stage")
            enabled: fileMenu.file !== null && !fileMenu.file.staged
            onTriggered: gitModel.stage(fileMenu.file.path, fileMenu.root)
        }
        PanelMenuItem {
            text: qsTr("Unstage")
            enabled: fileMenu.file !== null && fileMenu.file.staged
            onTriggered: gitModel.unstage(fileMenu.file.path, fileMenu.root)
        }
        MenuSeparator {}
        PanelMenuItem {
            text: fileMenu.file && fileMenu.file.untracked ? qsTr("Delete…") : qsTr("Discard Changes…")
            onTriggered: discardDialog.ask(fileMenu.file, fileMenu.root)
        }
    }

    // --- committed vs the default branch ---------------------------------------------------
    // Pinned above the commit box. Open, its files take up to half the room
    // and scroll on their own.
    Item {
        id: committedArea
        visible: panel.hasRepository && gitModel.branchDiffBase.length > 0 && gitModel.branchDiffFiles.length > 0
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: commitArea.top
        height: visible ? committedHeader.height + committedList.height : 0

        SectionHeader {
            id: committedHeader
            width: parent.width
            title: qsTr("Committed vs %1  %2").arg(gitModel.branchDiffBase).arg(gitModel.branchDiffFiles.length)
            open: panel.committedOpen
            onToggled: panel.committedOpen = !panel.committedOpen
        }
        ListView {
            id: committedList
            readonly property real room: commitArea.y - header.y - header.height
            readonly property int rowHeight: Math.round(24 * config.sidebarTextScale)
            visible: panel.committedOpen
            anchors.top: committedHeader.bottom
            width: parent.width
            height: visible ? Math.max(0, Math.min(count * rowHeight, room / 2 - committedHeader.height)) : 0
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            // As for the list above: a refresh keeps the scroll position.
            readonly property var files: gitModel.branchDiffFiles
            property string filesKey: ""
            property string filesRoot: ""
            function load() {
                const key = JSON.stringify(files)
                if (key === filesKey && filesRoot === panel.root) return
                const y = filesRoot === panel.root ? contentY - originY : 0
                filesKey = key
                filesRoot = panel.root
                model = files
                forceLayout()
                contentY = originY + Math.max(0, Math.min(y, contentHeight - height))
            }
            onFilesChanged: load()
            Component.onCompleted: load()

            delegate: FileRow {
                required property var modelData
                file: modelData
                width: ListView.view.width
                onClicked: panel.showChanges(gitModel.repositoryRoot, "branch", gitModel.branchDiffBase, file.path)
            }
        }
    }

    // --- commit box ---------------------------------------------------------------------
    Rectangle {
        id: commitArea
        visible: panel.hasRepository
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        // Tall enough for the box and buttons at any text size.
        height: panel.hasRepository ? commitButtons.y + commitButtons.height + 10 : 0
        color: appTheme.crust

        // Said before the click, as skipping the person's own checks silently
        // would be wrong.
        Text {
            id: hooksNote
            objectName: "hooksNote"
            visible: gitModel.hooksNote.length > 0
            y: 10
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            wrapMode: Text.Wrap
            text: gitModel.hooksNote
            textFormat: Text.PlainText
            color: appTheme.overlay0
            font.pixelSize: panel.small
        }
        Rectangle {
            id: commitBox
            y: hooksNote.visible ? hooksNote.y + hooksNote.height + 8 : 10
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            height: Math.round(84 * config.sidebarTextScale)
            radius: Math.min(4, appTheme.radius)
            color: appTheme.background
            border.color: commitField.activeFocus ? appTheme.accent : appTheme.surface0

            ScrollView {
                anchors.fill: parent
                anchors.margins: 1
                anchors.bottomMargin: Math.round(26 * config.sidebarTextScale)
                TextArea {
                    id: commitField
                    wrapMode: TextEdit.Wrap
                    color: appTheme.foreground
                    selectionColor: appTheme.accent
                    selectedTextColor: appTheme.accentForeground
                    font.family: config.fontFamily
                    font.pixelSize: Math.round(12 * config.sidebarTextScale)
                    leftPadding: 6
                    rightPadding: 6
                    topPadding: 4
                    bottomPadding: 4
                    background: null
                    Text {
                        x: commitField.leftPadding
                        y: commitField.topPadding
                        visible: commitField.text.length === 0 && !commitField.preeditText
                        text: qsTr("Commit message… (Ctrl+Enter)")
                        color: appTheme.overlay0
                        font: commitField.font
                    }
                    // Only while the box has focus, so the shortcut never
                    // commits a draft from a terminal pane.
                    Keys.onPressed: (event) => {
                        if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                                && (event.modifiers & Qt.ControlModifier)) {
                            panel.commitNow()
                            event.accepted = true
                        }
                    }
                }
            }
            Text {
                anchors.left: parent.left
                anchors.leftMargin: 7
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 4
                height: Math.round(20 * config.sidebarTextScale)
                verticalAlignment: Text.AlignVCenter
                text: qsTr("%1 staged").arg(gitModel.stagedCount)
                color: appTheme.overlay0
                font.pixelSize: panel.small
            }
        }
        RowLayout {
            id: commitButtons
            anchors.top: commitBox.bottom
            anchors.topMargin: 8
            anchors.left: commitBox.left
            anchors.right: commitBox.right
            spacing: 6
            SmallButton {
                Layout.fillWidth: !finishButton.visible
                Layout.minimumWidth: Math.round(80 * config.sidebarTextScale)
                primary: true
                label: gitModel.operation === "commit" ? qsTr("Committing…") : qsTr("Commit")
                enabled: commitField.text.trim().length > 0 && gitModel.operation.length === 0
                onClicked: panel.commitNow()
            }
            SmallButton {
                id: finishButton
                visible: panel.canFinish(panel.row)
                Layout.fillWidth: true
                label: qsTr("Finish %1 ▾").arg(panel.row ? panel.row.branch : "")
                onClicked: finishMenu.show(panel.row)
            }
        }
    }

    // What ends the branch's work, for the worktree whose button opened it.
    PanelMenu {
        id: finishMenu
        property var row: null
        // prModel shows the selected worktree's pull request.
        readonly property bool prHere: row !== null && prModel.repositoryRoot === row.path
        function show(r) {
            row = r
            popup(finishButton, 0, -implicitHeight - 4)
        }
        PanelMenuItem {
            readonly property bool exists: finishMenu.prHere && panel.prState === "pullRequest"
            text: exists ? qsTr("View PR #%1").arg(prModel.number) : qsTr("Open PR…")
            enabled: exists || (finishMenu.prHere && panel.prState === "none" && prModel.operation.length === 0)
            onTriggered: exists ? prModel.openInBrowser() : prDialog.ask()
        }
        PanelMenuItem {
            text: qsTr("Merge into %1…").arg(panel.target)
            enabled: !worktreeModel.busy
            onTriggered: mergeDialog.ask(finishMenu.row)
        }
        PanelMenuItem {
            text: qsTr("Remove Worktree…")
            enabled: !worktreeModel.busy
            onTriggered: removeDialog.ask(finishMenu.row)
        }
    }

    // --- dialogs ------------------------------------------------------------------------
    ThemedDialog {
        id: discardDialog
        property var file: null
        // The worktree the question is about.
        property string root: ""
        function ask(f, r) {
            file = f
            root = r
            open()
        }
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        implicitWidth: Math.min(420, (parent ? parent.width : 500) - 80)
        Material.roundedScale: appTheme.radius
        title: !file ? "" : file.isDirectory ? qsTr("Delete untracked directory?")
               : file.untracked ? qsTr("Delete untracked file?") : qsTr("Discard changes?")
        Label {
            width: discardDialog.availableWidth
            wrapMode: Text.WordWrap
            text: !discardDialog.file ? ""
                  : discardDialog.file.isDirectory
                    ? qsTr("This permanently deletes the directory “%1” and everything in it. This cannot be undone.").arg(discardDialog.file.path)
                  : discardDialog.file.untracked
                    ? qsTr("This permanently deletes the untracked file “%1”. This cannot be undone.").arg(discardDialog.file.path)
                    : qsTr("All changes to “%1”, staged and unstaged, will be lost. This cannot be undone.").arg(discardDialog.file.path)
        }
        footer: DialogButtonBox {
            Button {
                text: qsTr("Cancel")
                flat: true
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            Button {
                text: discardDialog.file && discardDialog.file.untracked ? qsTr("Delete") : qsTr("Discard")
                flat: true
                Material.foreground: appTheme.error
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
        onAccepted: if (file) gitModel.discard(file.path, root)
    }

    // The result of a pull, push, or failed operation. Long output (a pull's
    // diffstat) scrolls in a capped box under a one-line summary.
    ThemedDialog {
        id: resultDialog
        property string output: ""
        property string summary: ""
        property bool long: false
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        standardButtons: Dialog.Ok
        implicitWidth: Math.min(520, (parent ? parent.width : 600) - 80)
        Material.roundedScale: appTheme.radius

        function show(title, success, text, root) {
            const trimmed = text.trim()
            const lines = trimmed.length > 0 ? trimmed.split("\n") : []
            // A worktree no longer shown is named.
            if (root !== panel.root) title = qsTr("%1 in %2").arg(title).arg(panel.nameOf(root))
            resultDialog.title = success ? qsTr("%1 succeeded").arg(title) : qsTr("%1 failed").arg(title)
            if (!success && trimmed === gitModel.nothingStagedMessage())
                resultDialog.title = qsTr("Nothing was committed")
            output = trimmed
            long = lines.length > 4
            if (lines.length === 0) {
                summary = success ? qsTr("Done.") : qsTr("git gave no reason.")
            } else if (!long) {
                summary = trimmed
            } else {
                // The first line, plus git's "N files changed" tally when there is one.
                const first = lines.find(l => l.trim().length > 0) || ""
                const tally = [...lines].reverse().find(l => /files? changed/.test(l))
                summary = tally && tally.trim() !== first ? first + "\n" + tally.trim() : first
            }
            open()
        }

        Column {
            width: resultDialog.availableWidth
            spacing: 10
            Label {
                width: parent.width
                text: resultDialog.summary
                wrapMode: Text.WordWrap
            }
            Rectangle {
                visible: resultDialog.long
                width: parent.width
                height: Math.min(outputText.implicitHeight + 12, 240)
                radius: Math.min(4, appTheme.radius)
                color: appTheme.background
                border.color: appTheme.surface0
                ScrollView {
                    anchors.fill: parent
                    anchors.margins: 6
                    clip: true
                    TextEdit {
                        id: outputText
                        text: resultDialog.output
                        readOnly: true
                        selectByMouse: true
                        color: appTheme.foreground
                        selectionColor: appTheme.accent
                        font.family: config.fontFamily
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    }
                }
            }
        }
    }

    // Merge re-reads ahead commits and uncommitted files first so it never
    // claims success on "Already up to date" while uncommitted changes sit
    // behind in the worktree. When there are uncommitted changes, the dialog
    // lets you draft/enter a commit message and Stage All + Commit + Merge in
    // one step, or go to its files to stage selectively.
    ThemedDialog {
        id: mergeDialog
        objectName: "mergeDialog"
        property var row: null
        property string branch: ""
        property string message: ""
        property bool canMerge: true
        property bool hasUncommitted: false
        property bool checking: false
        property var files: []
        property bool moreFiles: false
        readonly property bool willCommitAndMerge: hasUncommitted && mergeCommitField.text.trim().length > 0
        // The main checkout and its branch when asked.
        property string primary: ""
        property string target: ""
        // Opens at once and fills in when the status read (off the GUI
        // thread) comes back.
        // The main checkout comes from the rows themselves: opened from
        // onRowsChanged (the proof card's Merge it, before the list had
        // loaded), panel.mainRow may not have caught up yet.
        function ask(r) {
            const main = panel.mainOf(panel.rows)
            row = r
            branch = r.branch
            primary = main ? main.path : ""
            target = panel.targetOf(main)
            checking = true
            message = qsTr("Checking '%1'…").arg(r.branch)
            canMerge = false
            hasUncommitted = false
            files = []
            moreFiles = false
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
            standardButton(Dialog.Apply).text = qsTr("Choose Files")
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
                TextField {
                    id: mergeCommitField
                    width: parent.width
                    placeholderText: qsTr("Commit message to stage all, commit & merge…")
                    onTextChanged: mergeDialog.syncOkButton()
                    onAccepted: if (mergeDialog.willCommitAndMerge) mergeDialog.accept()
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
        }
        onApplied: {
            close()
            if (row) {
                panel.uncommittedOpen = true
                panel.selectRow(row)
                win.showPanel("changes")
            }
        }
        onAccepted: {
            if (checking) return
            if (willCommitAndMerge && row) worktreeModel.commitAndMerge(row.path, branch, mergeCommitField.text, primary, target)
            else if (canMerge && row) worktreeModel.merge(row.path, branch, primary, target)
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
        property string primary: ""
        // Opens at once and fills in when the status read (off the GUI
        // thread) comes back; Remove waits for it.
        function ask(r) {
            row = r
            primary = panel.mainRow ? panel.mainRow.path : ""
            checking = true
            force = false
            warn = false
            message = qsTr("Checking '%1'…").arg(r.branch)
            worktreeModel.removeCheck(r.path, r.branch, r.hasPane, panel.target)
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
        onAccepted: if (!checking) worktreeModel.remove(row.path, row.branch, force, primary)
    }
}
