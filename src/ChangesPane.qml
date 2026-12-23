import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQml.Models
import Cortland

// A changes pane, as on the Mac: a bar with the Uncommitted / This turn /
// This session switch, Rewind, Undo Rewind, and Collapse All; the file list
// for two or more files; then each file's diff with line numbers, collapsible
// and markable as Viewed. Keyboard review: j/k change blocks, J/K files,
// v Viewed, x collapse, s stage or unstage, o open in the editor.
//
// It stands in the pane grid beside terminals, so it answers the few things
// the grid and window ask of any pane.
FocusScope {
    id: pane

    property string paneId: ""
    property bool dimmed: false
    property alias model: changes
    // What the grid and window read from a pane.
    readonly property bool isChangesPane: true
    readonly property bool isEditorPane: false
    readonly property bool isTerminal: false
    readonly property string workingDirectory: changes.repositoryRoot
    readonly property string branch: ""
    readonly property bool inWorktree: false
    readonly property string paneTitle: changes.title
    function hasRunningProcess() { return false }
    function foregroundProcess() { return "" }
    function openFind() {}

    // Shows another worktree; false, staying on this one, with review comments
    // unsent or one being written.
    function retarget(root, followedPane) {
        if (commentEditor.visible || rewindDialog.visible) return false
        if (!changes.retarget(root, followedPane)) return false
        cursor = -1
        commentAnchor = -1
        clearSelection()
        return true
    }

    signal openFile(string path)
    // The bar's close button: the grid removes this pane.
    signal closeRequested()

    // The display row keyboard review acts from: the last row a key moved to.
    property int cursor: -1
    // The last line whose gutter was clicked, where Shift+click extends from.
    property int commentAnchor: -1
    // Lines selected by dragging over the code (display rows, -1 for none):
    // Ctrl+C copies them, c comments on them.
    property int selFrom: -1
    property int selTo: -1
    readonly property bool hasSelection: selFrom >= 0 && selTo >= 0
    function isSelected(row) {
        return hasSelection && row >= Math.min(selFrom, selTo) && row <= Math.max(selFrom, selTo)
    }
    function clearSelection() { selFrom = -1; selTo = -1 }
    function copySelection() {
        if (hasSelection) desktop.copyText(changes.linesText(selFrom, selTo))
    }
    function commentOnSelection() {
        if (!hasSelection) return false
        const a = Math.min(selFrom, selTo), b = Math.max(selFrom, selTo)
        cursor = b
        // The comment marks those lines from here on.
        clearSelection()
        openComment(a, b)
        return true
    }
    // `[diff] font_size` (unset follows `[editor] font_size`), as on the Mac.
    readonly property int diffSize: Math.round(config.diffFontSize)
    readonly property int lineHeight: Math.round(diffSize * 1.45)
    // One line of diff text as laid out, which a wrapped row adds per line.
    readonly property real textHeight: diffMetrics.height
    FontMetrics { id: diffMetrics; font.family: pane.mono; font.pixelSize: pane.diffSize }
    readonly property int numberWidth: Math.round(diffSize * 3.2)
    readonly property string mono: config.fontFamily.length > 0 ? config.fontFamily : "monospace"

    ChangesModel {
        id: changes
        active: pane.visible
        onScrollRequested: (row) => { list.scrollRow = row; list.scrollCentered = false; Qt.callLater(list.settle) }
        // A risk warning's line: in the middle, so what's around it shows.
        onLineRequested: (row) => { list.scrollRow = row; list.scrollCentered = true; Qt.callLater(list.settle) }
        onFailed: (title, message) => { failure.title = title; failure.text = message; failure.open() }
    }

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
    function escaped(s) {
        return s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
    }
    function detab(s) { return s.replace(/\t/g, "    ") }

    // --- keyboard review --------------------------------------------------------------
    function topRow() {
        const i = list.indexAt(10, list.contentY + 1)
        return i >= 0 ? i : 0
    }
    // The cursor while it is on screen, otherwise the row at the top.
    function anchorRow() {
        const top = topRow()
        const bottom = list.indexAt(10, list.contentY + list.height - 2)
        if (cursor >= top && (bottom < 0 || cursor <= bottom)) return cursor
        return top
    }
    function moveTo(row, quarter) {
        if (row < 0) return
        cursor = row
        if (quarter) {
            list.positionViewAtIndex(row, ListView.Beginning)
            list.contentY = Math.max(list.originY, list.contentY - list.height / 4)
        } else {
            list.positionViewAtIndex(row, ListView.Beginning)
        }
    }
    function scrollBy(dy) {
        const max = Math.max(list.originY, list.originY + list.contentHeight - list.height)
        list.contentY = Math.max(list.originY, Math.min(max, list.contentY + dy))
    }
    // A comment on display rows from..to; `existing` is {id, text} to edit one.
    function openComment(from, to, existing) {
        const prepared = changes.prepareComment(from, to)
        if (!prepared.path) return
        commentEditor.show(from, to, prepared.quote, existing || null)
    }
    // The review bar's primary action: copy, send, or choose an agent.
    function sendComments() {
        const mode = changes.sendMode()
        reviewBar.mode = mode
        if (mode.kind === "choose") agentMenu.popup(sendButton, 0, -agentMenu.implicitHeight - 4)
        else changes.deliverComments(mode.kind === "send" ? mode.agents[0].id : "")
    }
    function handleKey(event) {
        // Ctrl+Enter sends the comments, as Cmd+Return does on the Mac.
        if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                && (event.modifiers & Qt.ControlModifier) && changes.commentCount > 0) {
            sendComments()
            return true
        }
        // Ctrl+C (or the terminal's Ctrl+Shift+C) copies the selected lines.
        if (event.key === Qt.Key_C && (event.modifiers & Qt.ControlModifier) && hasSelection) {
            copySelection()
            return true
        }
        if (event.key === Qt.Key_Escape && hasSelection) {
            clearSelection()
            return true
        }
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) return false
        const shift = event.modifiers & Qt.ShiftModifier
        const page = list.height - lineHeight
        switch (event.key) {
        case Qt.Key_J:
            if (shift) moveTo(changes.nextFileRow(anchorRow(), true), false)
            else moveTo(changes.nextBlockRow(anchorRow(), true), true)
            return true
        case Qt.Key_K:
            if (shift) moveTo(changes.nextFileRow(anchorRow() + 1, false), false)
            else moveTo(changes.nextBlockRow(anchorRow(), false), true)
            return true
        case Qt.Key_V: {
            const path = changes.pathAt(anchorRow())
            if (path.length === 0 || changes.isConflicted(path)) return true
            const viewed = !changes.isViewed(path)
            changes.setViewed(path, viewed)
            // Marking a file Viewed moves on to the next one not yet viewed.
            if (viewed) moveTo(changes.nextUnviewedRow(path), false)
            else moveTo(changes.fileRow(path), false)
            return true
        }
        case Qt.Key_X: {
            const path = changes.pathAt(anchorRow())
            if (path.length > 0) { changes.toggleCollapsed(path); moveTo(changes.fileRow(path), false) }
            return true
        }
        case Qt.Key_S: {
            const path = changes.pathAt(anchorRow())
            if (path.length > 0) changes.stageToggle(path)
            return true
        }
        case Qt.Key_C: {
            // The selected lines; else the change block at the cursor, or
            // the next one below it.
            if (commentOnSelection()) return true
            const block = changes.blockAt(anchorRow())
            if (block.from !== undefined) { cursor = block.from; openComment(block.from, block.to) }
            return true
        }
        case Qt.Key_O: {
            const path = changes.pathAt(anchorRow())
            if (path.length > 0) pane.openFile(changes.absolutePath(path))
            return true
        }
        case Qt.Key_Down: scrollBy(3 * lineHeight); return true
        case Qt.Key_Up: scrollBy(-3 * lineHeight); return true
        case Qt.Key_PageDown: scrollBy(page); return true
        case Qt.Key_PageUp: scrollBy(-page); return true
        case Qt.Key_Space: scrollBy(shift ? -page : page); return true
        case Qt.Key_Home: list.positionViewAtBeginning(); return true
        case Qt.Key_End: list.positionViewAtEnd(); return true
        }
        return false
    }
    Keys.onPressed: (event) => { if (handleKey(event)) event.accepted = true }

    Rectangle {
        anchors.fill: parent
        color: appTheme.background
    }
    TapHandler { onTapped: { pane.forceActiveFocus(); pane.clearSelection() } }

    // --- the bar ---------------------------------------------------------------------
    component BarButton: Rectangle {
        id: bb
        property string label
        property string tip
        // The action to take: filled with the accent.
        property bool primary: false
        signal clicked()
        implicitWidth: bbText.implicitWidth + 16
        implicitHeight: 22
        radius: Math.min(4, appTheme.radius)
        color: primary ? (bbHover.hovered && enabled ? Qt.lighter(appTheme.accent, 1.1) : appTheme.accent)
                       : bbHover.hovered && enabled ? Qt.lighter(appTheme.mantle, 1.4) : appTheme.mantle
        border.color: primary ? "transparent" : appTheme.surface1
        opacity: enabled ? 1 : 0.5
        Text {
            id: bbText
            anchors.centerIn: parent
            text: bb.label
            color: bb.primary ? appTheme.accentForeground : appTheme.foreground
            font.pixelSize: 11
        }
        HoverHandler { id: bbHover; cursorShape: bb.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor }
        TapHandler { onTapped: if (bb.enabled) bb.clicked() }
        ToolTip.visible: bbHover.hovered && tip.length > 0
        ToolTip.delay: 600
        ToolTip.text: tip
    }

    Rectangle {
        id: bar
        width: parent.width
        height: 34
        color: appTheme.mantle
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: appTheme.surface0 }

        // Short labels when the switch and the buttons would collide.
        readonly property bool tight: (changes.offersScopes ? scopes.implicitWidth : 0) + 420 > width

        // The scope switch, as a segmented control.
        Row {
            id: scopes
            visible: changes.offersScopes
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            Repeater {
                model: changes.scopeTitles
                delegate: Rectangle {
                    id: seg
                    required property string modelData
                    required property int index
                    readonly property bool selected: changes.scope === index
                    width: segText.implicitWidth + 20
                    height: 22
                    color: selected ? appTheme.surface1 : segHover.hovered ? appTheme.surface0 : appTheme.mantle
                    border.color: appTheme.surface0
                    radius: index === 0 || index === 2 ? Math.min(4, appTheme.radius) : 0
                    Text {
                        id: segText
                        anchors.centerIn: parent
                        text: seg.modelData
                        color: appTheme.foreground
                        opacity: seg.selected ? 1 : 0.7
                        font.pixelSize: 11
                        font.weight: seg.selected ? Font.DemiBold : Font.Normal
                    }
                    HoverHandler { id: segHover }
                    TapHandler { onTapped: { changes.scope = seg.index; pane.cursor = -1 } }
                }
            }
        }
        Text {
            visible: !changes.offersScopes
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            text: changes.title
            color: appTheme.foreground
            font.pixelSize: 12
            font.weight: Font.DemiBold
        }

        Row {
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8
            // Open PR / PR #N, from the Changes panel's model when it follows this
            // repository (focusing this pane makes it do so).
            BarButton {
                readonly property bool ours: prModel.repositoryRoot.length > 0
                                             && prModel.repositoryRoot === changes.repositoryRoot
                visible: ours && (prModel.state === "none" || prModel.state === "pullRequest")
                enabled: prModel.operation.length === 0
                label: prModel.state === "pullRequest" ? qsTr("PR #%1").arg(prModel.number)
                       : prModel.operation === "create" ? qsTr("Opening PR…") : qsTr("Open PR…")
                tip: prModel.state === "pullRequest" ? qsTr("Open %1 in the browser").arg(prModel.url)
                     : qsTr("Push this branch and open a pull request with gh")
                onClicked: prModel.state === "pullRequest" ? prModel.openInBrowser() : prDialog.ask()
                onOursChanged: if (ours && pane.visible) prModel.ensureFresh()
                Connections {
                    target: pane
                    function onVisibleChanged() {
                        if (pane.visible && prModel.repositoryRoot === changes.repositoryRoot) prModel.ensureFresh()
                    }
                }
            }
            BarButton {
                visible: changes.showsUndoRewind
                enabled: changes.undoRewindEnabled
                label: bar.tight ? qsTr("Undo") : qsTr("Undo Rewind")
                tip: changes.undoRewindToolTip
                onClicked: changes.undoRewind()
            }
            BarButton {
                visible: changes.showsRewind
                enabled: changes.rewindEnabled
                label: qsTr("Rewind…")
                tip: changes.rewindToolTip
                onClicked: rewindDialog.ask()
            }
            BarButton {
                visible: changes.fileCount > 0
                label: bar.tight ? (changes.allCollapsed ? "\u229e" : "\u229f")
                       : changes.allCollapsed ? qsTr("Expand All") : qsTr("Collapse All")
                tip: bar.tight ? (changes.allCollapsed ? qsTr("Expand All") : qsTr("Collapse All")) : ""
                onClicked: changes.toggleAllCollapsed()
            }
            BarButton {
                label: "\u2715"
                tip: qsTr("Close Pane (Ctrl+Shift+Alt+W)")
                onClicked: pane.closeRequested()
            }
        }
    }

    // --- checks: the project's test and lint commands after a turn (verify.h) ---------
    Rectangle {
        id: checksBar
        objectName: "checksBar"
        readonly property string root: changes.sourceKind === "uncommitted" ? changes.repositoryRoot : ""
        readonly property var vs: { verifyModel.revision; return verifyModel.stateFor(root) }
        readonly property string status: vs.status || "off"
        readonly property var checks: vs.checks || []
        readonly property bool shown: root.length > 0 && status !== "off"
        // The check whose output shows below the row; -1 for none.
        property int expanded: -1
        readonly property var expandedCheck: !collapsed && expanded >= 0 && expanded < checks.length ? checks[expanded] : null
        // Every check passed: the row folds into one green pill until
        // clicked; a new run or any failure shows every pill again.
        readonly property bool allPassed: status === "done" && checks.length > 0 && (vs.passed || 0) === checks.length
        property bool showAll: false
        readonly property bool collapsed: allPassed && !showAll
        onStatusChanged: if (status === "running") showAll = false
        onRootChanged: { expanded = -1; if (root.length > 0) verifyModel.refresh(root) }
        Connections {
            target: pane
            function onVisibleChanged() { if (pane.visible && checksBar.root.length > 0) verifyModel.refresh(checksBar.root) }
        }

        function tone(state) {
            switch (state) {
            case "passed": return appTheme.success
            case "failed": case "timedOut": return appTheme.error
            case "running": case "waitTimedOut": return appTheme.warning
            default: return appTheme.overlay0
            }
        }
        function detail(c) {
            const secs = (c.durationMs / 1000).toFixed(c.durationMs < 10000 ? 1 : 0)
            switch (c.state) {
            case "passed": return qsTr("passed in %1 s").arg(secs) + (c.reason ? " (" + c.reason + ")" : "")
            case "failed": return c.exitCode >= 0 ? qsTr("failed with exit code %1 after %2 s").arg(c.exitCode).arg(secs)
                                                  : qsTr("failed after %1 s").arg(secs)
            case "timedOut": return c.reason || qsTr("timed out after %1 s").arg(vs.timeoutSeconds)
            case "waitTimedOut": return c.reason
            case "running": return c.waiting ? qsTr("waiting for %1; its timeout doesn't run meanwhile").arg(c.lockName || qsTr("a lock"))
                                             : qsTr("running")
            case "queued": return qsTr("waiting to run")
            default: return qsTr("stopped: a newer turn restarted the checks")
            }
        }

        anchors.top: bar.bottom
        width: parent.width
        visible: shown
        height: shown ? checksColumn.implicitHeight : 0
        color: appTheme.mantle
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: appTheme.surface0 }

        Column {
            id: checksColumn
            width: parent.width

            // One row: a summary and a pill per check on the left, the
            // actions on the right; or why there are no results. A
            // repository's verify.toml that came from its remote is asked
            // about in a dialog (VerifyDialog.qml); here it only says so.
            Item {
                width: parent.width
                height: Math.max(32, checksRow.implicitHeight + 10)
                Flow {
                    id: checksRow
                    x: 12
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 6
                    width: parent.width - 24 - checksButtons.width - 17
                    Text {
                        id: checksLabel
                        height: 22
                        verticalAlignment: Text.AlignVCenter
                        rightPadding: 4
                        text: qsTr("Checks")
                        color: checksLabelHover.hovered ? appTheme.accent : appTheme.foreground
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                        font.underline: checksLabelHover.hovered
                        // Where the checks are defined, to read or change them.
                        readonly property string source: checksBar.vs.source === "config" ? config.path
                                                         : checksBar.vs.source === "file" ? checksBar.vs.file : ""
                        HoverHandler {
                            id: checksLabelHover
                            enabled: checksLabel.source.length > 0
                            cursorShape: Qt.PointingHandCursor
                        }
                        TapHandler {
                            enabled: checksLabel.source.length > 0
                            gesturePolicy: TapHandler.ReleaseWithinBounds
                            onTapped: pane.openFile(checksLabel.source)
                        }
                        ToolTip.visible: checksLabelHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Open %1").arg(source)
                    }
                    // Every check passed: one green pill, which opens the row.
                    CheckPill {
                        visible: checksBar.collapsed
                        check: ({ state: "passed" })
                        label: (checksBar.checks.length === 1 ? qsTr("Check passed") : qsTr("All %1 checks passed").arg(checksBar.checks.length))
                               + (summary.when.length > 0 ? "  ·  " + summary.when : "")
                        chevron: "▼"
                        tip: qsTr("Show each check")
                        onClicked: checksBar.showAll = true
                    }
                    CheckSummary {
                        id: summary
                        vs: checksBar.vs
                        visible: !checksBar.collapsed && headline.length > 0
                        height: 22
                        verticalAlignment: Text.AlignVCenter
                        rightPadding: 2
                    }
                    Repeater {
                        model: !checksBar.collapsed && (checksBar.status === "running" || checksBar.status === "done") ? checksBar.checks : []
                        delegate: CheckPill {
                            id: chip
                            required property var modelData
                            required property int index
                            readonly property bool settled: modelData.state !== "running" && modelData.state !== "queued"
                            readonly property bool failed: modelData.state === "failed" || modelData.state === "timedOut" || modelData.state === "waitTimedOut"
                            check: modelData
                            open: checksBar.expanded === index
                            chevron: failed ? (open ? "▲" : "▼") : ""
                            height: 22
                            opacity: checksBar.vs.stale ? 0.7 : 1
                            onClicked: checksBar.expanded = open ? -1 : index
                            tip: modelData.command + "\n" + checksBar.detail(modelData)
                                 + (settled ? "\n" + (open ? qsTr("Click to hide its output") : qsTr("Click to show its output")) : "")
                        }
                    }
                    // All passed and opened: fold it back into one pill.
                    Text {
                        visible: checksBar.allPassed && checksBar.showAll
                        height: 22
                        verticalAlignment: Text.AlignVCenter
                        leftPadding: 2
                        text: "▲"
                        color: hideHover.hovered ? appTheme.foreground : appTheme.overlay0
                        font.pixelSize: 8
                        HoverHandler { id: hideHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler { onTapped: { checksBar.showAll = false; checksBar.expanded = -1 } }
                        ToolTip.visible: hideHover.hovered
                        ToolTip.delay: 400
                        ToolTip.text: qsTr("Fold into one pill")
                    }
                    Text {
                        visible: text.length > 0
                        height: 22
                        verticalAlignment: Text.AlignVCenter
                        text: checksBar.vs.elsewhere && checksBar.status === "idle" ? qsTr("not run here; the worker's own are on its row in Agents")
                              : checksBar.vs.elsewhere && checksBar.status === "done" ? qsTr("run by you; the worker's own are on its row in Agents")
                              : checksBar.status === "idle" ? qsTr("not run yet")
                              : checksBar.status === "checking" ? qsTr("checking where .cortland/verify.toml came from…")
                              : checksBar.status === "untrusted" ? (checksBar.vs.asked ? qsTr("waiting for your answer about .cortland/verify.toml")
                                                                                       : qsTr("not run: .cortland/verify.toml needs your OK"))
                              : checksBar.status === "declined" ? qsTr("Checks off for this repo")
                              : checksBar.status === "error" || checksBar.status === "unavailable" ? checksBar.vs.reason
                              : ""
                        color: checksBar.status === "error" || checksBar.status === "unavailable" ? appTheme.error
                                                                                                    : appTheme.overlay0
                        font.pixelSize: 11
                        elide: Text.ElideRight
                        width: Math.min(implicitWidth, Math.max(60, checksRow.width - checksLabel.width - 20))
                    }
                }
                // Results on the left, actions on the right, a rule between.
                Rectangle {
                    anchors.right: checksButtons.left
                    anchors.rightMargin: 8
                    anchors.verticalCenter: parent.verticalCenter
                    width: 1
                    height: 18
                    color: appTheme.surface1
                    visible: checksButtons.implicitWidth > 0
                }
                Row {
                    id: checksButtons
                    anchors.right: parent.right
                    anchors.rightMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 6
                    BarButton {
                        // Not for a check that only gave up waiting for a lock: nothing to fix.
                        visible: checksBar.status === "done" && (checksBar.vs.repairable || 0) > 0
                        primary: true
                        label: bar.tight ? qsTr("Send failures") : qsTr("Send failures to agent")
                        tip: qsTr("Send each failed command, its exit code and the end of its output to the agent")
                        onClicked: verifyModel.sendFailures(checksBar.root)
                    }
                    BarButton {
                        visible: checksBar.status === "declined" || checksBar.status === "untrusted"
                        label: checksBar.status === "declined" ? qsTr("Change…") : qsTr("Review…")
                        tip: qsTr("Show what this repo's .cortland/verify.toml runs, and choose whether it may")
                        onClicked: verifyModel.review(checksBar.root)
                    }
                    BarButton {
                        visible: checksBar.status !== "declined" && checksBar.status !== "error" && checksBar.status !== "untrusted"
                        enabled: checksBar.status !== "running"
                        label: checksBar.status === "running" ? qsTr("Running…") : qsTr("Run checks")
                        tip: qsTr("Run this project's checks now")
                        onClicked: verifyModel.run(checksBar.root)
                    }
                }
            }

            // A note: where failures went, or why they weren't sent.
            Item {
                visible: (checksBar.vs.note || "").length > 0
                width: parent.width
                height: visible ? 22 : 0
                Text {
                    x: 12
                    width: parent.width - 48
                    anchors.verticalCenter: parent.verticalCenter
                    text: checksBar.vs.note || ""
                    color: appTheme.overlay0
                    font.pixelSize: 11
                    elide: Text.ElideRight
                }
                Text {
                    anchors.right: parent.right
                    anchors.rightMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    text: "×"
                    color: appTheme.foreground
                    TapHandler { onTapped: verifyModel.clearNote(checksBar.root) }
                }
            }

            // The clicked check's output tail.
            Rectangle {
                visible: checksBar.expandedCheck !== null
                width: parent.width
                height: visible ? Math.min(outputText.implicitHeight + 34, Math.max(120, pane.height * 0.4)) : 0
                color: appTheme.background
                Rectangle { width: parent.width; height: 1; color: appTheme.surface0 }
                Text {
                    id: outputHeader
                    x: 12
                    y: 6
                    width: parent.width - 24
                    text: checksBar.expandedCheck ? checksBar.expandedCheck.command + "  ·  " + checksBar.detail(checksBar.expandedCheck) : ""
                    color: checksBar.expandedCheck ? checksBar.tone(checksBar.expandedCheck.state) : appTheme.foreground
                    font.family: pane.mono
                    font.pixelSize: 11
                    elide: Text.ElideRight
                }
                Flickable {
                    id: outputFlick
                    anchors.top: outputHeader.bottom
                    anchors.topMargin: 6
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 12
                    anchors.bottomMargin: 6
                    clip: true
                    contentWidth: width
                    contentHeight: outputText.implicitHeight
                    boundsBehavior: Flickable.StopAtBounds
                    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
                    // The end of the output is what matters: start there.
                    onContentHeightChanged: contentY = Math.max(0, contentHeight - height)
                    TextEdit {
                        id: outputText
                        width: outputFlick.width - 14
                        readOnly: true
                        selectByMouse: true
                        wrapMode: TextEdit.WrapAnywhere
                        text: checksBar.expandedCheck
                              ? (checksBar.expandedCheck.outputTail.length > 0 ? checksBar.expandedCheck.outputTail : qsTr("(no output)"))
                              : ""
                        color: appTheme.foreground
                        selectionColor: Qt.alpha(appTheme.accent, 0.4)
                        font.family: pane.mono
                        font.pixelSize: Math.max(10, pane.diffSize - 2)
                    }
                }
            }
        }
    }

    Rectangle {
        id: noteBar
        visible: changes.note.length > 0
        anchors.top: checksBar.bottom
        width: parent.width
        height: visible ? 26 : 0
        color: appTheme.surface0
        Text {
            objectName: "changesNote"
            x: 12
            width: parent.width - 48
            elide: Text.ElideRight
            anchors.verticalCenter: parent.verticalCenter
            text: changes.note
            color: appTheme.foreground
            font.pixelSize: 11
        }
        Text {
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            text: "×"
            color: appTheme.foreground
            TapHandler { onTapped: changes.clearNote() }
        }
    }

    Text {
        anchors.centerIn: list
        visible: changes.fileCount === 0
        text: changes.message
        color: changes.error.length > 0 ? appTheme.error : appTheme.overlay0
        font.pixelSize: 13
        width: Math.min(implicitWidth, list.width - 40)
        wrapMode: Text.WordWrap
        horizontalAlignment: Text.AlignHCenter
    }

    // --- the rows --------------------------------------------------------------------
    ListView {
        id: list
        objectName: "changesList"
        anchors.top: noteBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: reviewBar.top
        clip: true
        model: changes
        boundsBehavior: Flickable.StopAtBounds
        reuseItems: true
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
        // A click anywhere in the diff, even below its last line, clears a selection.
        TapHandler { onTapped: pane.clearSelection() }

        // A refresh rebuilds the rows; keep the reader where they were,
        // unless the model asked to show a file, which wins.
        property real keptY: 0
        property int scrollRow: -1
        property bool scrollCentered: false
        function settle() {
            if (scrollRow >= 0) {
                positionViewAtIndex(scrollRow, scrollCentered ? ListView.Center : ListView.Beginning)
                pane.cursor = scrollRow
                scrollRow = -1
                return
            }
            const max = Math.max(originY, originY + contentHeight - height)
            contentY = Math.max(originY, Math.min(keptY, max))
        }
        Connections {
            target: changes
            function onModelAboutToBeReset() { list.keptY = list.contentY }
            function onModelReset() { Qt.callLater(list.settle) }
        }

        delegate: DelegateChooser {
            role: "kind"

            DelegateChoice {
                roleValue: "listTotal"
                delegate: Item {
                    required property string text
                    width: ListView.view.width
                    height: 30
                    Text {
                        x: 14
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 4
                        text: parent.text
                        color: appTheme.overlay0
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                    }
                }
            }

            DelegateChoice {
                roleValue: "listFile"
                delegate: Rectangle {
                    id: lf
                    required property string path
                    required property string status
                    required property int added
                    required property int removed
                    required property bool viewed
                    required property bool countsShown
                    width: ListView.view.width
                    height: 22
                    color: lfHover.hovered ? appTheme.surface0 : "transparent"
                    HoverHandler { id: lfHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: { pane.moveTo(changes.fileRow(lf.path), false); pane.forceActiveFocus() } }
                    Text {
                        id: lfStatus
                        x: 14
                        width: 16
                        anchors.verticalCenter: parent.verticalCenter
                        text: lf.status
                        color: pane.statusColor(lf.status)
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                    }
                    Text {
                        anchors.left: lfStatus.right
                        anchors.right: lfCounts.left
                        anchors.rightMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        text: lf.path
                        color: appTheme.foreground
                        opacity: lf.viewed ? 0.5 : 1
                        font.pixelSize: 12
                        elide: Text.ElideMiddle
                    }
                    Text {
                        id: lfCounts
                        visible: lf.countsShown
                        anchors.right: parent.right
                        anchors.rightMargin: 14
                        anchors.verticalCenter: parent.verticalCenter
                        textFormat: Text.StyledText
                        text: "<font color='" + appTheme.success + "'>+" + lf.added + "</font> <font color='"
                              + appTheme.error + "'>−" + lf.removed + "</font>"
                        font.pixelSize: 11
                        font.family: pane.mono
                    }
                }
            }

            DelegateChoice {
                roleValue: "file"
                delegate: Rectangle {
                    id: fh
                    required property int index
                    required property string path
                    required property string status
                    required property string statusName
                    required property string originalPath
                    required property int added
                    required property int removed
                    required property bool collapsed
                    required property bool viewed
                    required property bool conflicted
                    required property bool countsShown
                    readonly property bool current: changes.pathAt(pane.cursor) === path && pane.cursor >= 0
                    width: ListView.view.width
                    height: 34
                    color: appTheme.mantle
                    Rectangle { width: parent.width; height: 1; color: appTheme.surface0 }
                    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: appTheme.surface0 }
                    // The file keyboard review acts on.
                    Rectangle { visible: fh.current; width: 3; height: parent.height; color: appTheme.accent }
                    HoverHandler { id: fhHover }
                    TapHandler {
                        onTapped: { changes.toggleCollapsed(fh.path); pane.cursor = changes.fileRow(fh.path); pane.forceActiveFocus() }
                    }

                    Text {
                        id: chevron
                        x: 10
                        width: 14
                        anchors.verticalCenter: parent.verticalCenter
                        text: fh.collapsed ? "▸" : "▾"
                        color: appTheme.overlay0
                        font.pixelSize: 12
                    }
                    Text {
                        id: fhStatus
                        anchors.left: chevron.right
                        width: 16
                        anchors.verticalCenter: parent.verticalCenter
                        text: fh.status
                        color: pane.statusColor(fh.status)
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                        ToolTip.visible: fhHover.hovered && fhStatusHover.hovered
                        ToolTip.text: fh.statusName
                        HoverHandler { id: fhStatusHover }
                    }
                    Text {
                        anchors.left: fhStatus.right
                        anchors.right: fhTrailing.left
                        anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        textFormat: Text.StyledText
                        elide: Text.ElideMiddle
                        text: (fh.originalPath.length > 0
                               ? "<font color='" + appTheme.overlay0 + "'>" + pane.escaped(fh.originalPath) + " → </font>" : "")
                              + pane.escaped(fh.path)
                        color: appTheme.foreground
                        font.pixelSize: 12
                        font.weight: Font.Medium
                    }
                    Row {
                        id: fhTrailing
                        anchors.right: parent.right
                        anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 12
                        Text {
                            visible: fh.countsShown
                            anchors.verticalCenter: parent.verticalCenter
                            textFormat: Text.StyledText
                            text: "<font color='" + appTheme.success + "'>+" + fh.added + "</font> <font color='"
                                  + appTheme.error + "'>−" + fh.removed + "</font>"
                            font.pixelSize: 11
                            font.family: pane.mono
                        }
                        // Viewed (v); not on a file with conflicts.
                        Row {
                            visible: !fh.conflicted
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 5
                            Rectangle {
                                anchors.verticalCenter: parent.verticalCenter
                                width: 13
                                height: 13
                                radius: 3
                                color: fh.viewed ? appTheme.accent : "transparent"
                                border.color: fh.viewed ? appTheme.accent : appTheme.overlay0
                                Text {
                                    anchors.centerIn: parent
                                    visible: fh.viewed
                                    text: "✓"
                                    color: appTheme.accentForeground
                                    font.pixelSize: 10
                                    font.bold: true
                                }
                            }
                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                text: qsTr("Viewed")
                                color: appTheme.foreground
                                opacity: 0.8
                                font.pixelSize: 11
                            }
                            HoverHandler { id: viewedHover; cursorShape: Qt.PointingHandCursor }
                            TapHandler { onTapped: changes.setViewed(fh.path, !fh.viewed) }
                            ToolTip.visible: viewedHover.hovered
                            ToolTip.delay: 600
                            ToolTip.text: qsTr("Mark as viewed (v)")
                        }
                        // Open File (o)
                        Text {
                            visible: fh.status !== "D"
                            anchors.verticalCenter: parent.verticalCenter
                            text: "↗"
                            color: openHover.hovered ? appTheme.foreground : appTheme.overlay0
                            font.pixelSize: 14
                            HoverHandler { id: openHover; cursorShape: Qt.PointingHandCursor }
                            TapHandler { onTapped: pane.openFile(changes.absolutePath(fh.path)) }
                            ToolTip.visible: openHover.hovered
                            ToolTip.delay: 600
                            ToolTip.text: qsTr("Open File (o)")
                        }
                    }
                }
            }

            DelegateChoice {
                roleValue: "line"
                delegate: Rectangle {
                    id: ln
                    required property int index
                    required property string rowKind
                    required property int number
                    required property int oldNumber
                    required property string text
                    required property string conflict
                    required property int emphasisStart
                    required property int emphasisLength
                    required property var comments
                    required property bool commented
                    // The line a risk warning's Show change asked for.
                    required property bool target
                    readonly property bool isAdded: rowKind === "added"
                    readonly property bool isRemoved: rowKind === "removed"
                    readonly property bool isHeader: rowKind === "hunk" || rowKind === "separator"
                    readonly property color tint: conflict === "ours" ? appTheme.success
                                                  : conflict === "theirs" ? appTheme.accent
                                                  : conflict === "base" ? appTheme.overlay0
                                                  : conflict === "marker" ? appTheme.palette(5)
                                                  : isAdded ? appTheme.success : isRemoved ? appTheme.error : "transparent"
                    width: ListView.view.width
                    // Long lines soft-wrap, as on the Mac; each row stays at
                    // least one line tall, with the gutter on its first line.
                    height: Math.max(pane.lineHeight, lineText.contentHeight + pane.lineHeight - pane.textHeight)
                    color: isHeader ? Qt.alpha(Qt.color(appTheme.accent), 0.08)
                           : tint.a > 0 ? Qt.rgba(tint.r, tint.g, tint.b, 0.12) : "transparent"
                    // The line a risk warning points at: outlined in the
                    // warning's color, so it's found at a glance.
                    Rectangle {
                        objectName: "targetLine"
                        visible: ln.target
                        anchors.fill: parent
                        color: Qt.alpha(Qt.color(appTheme.warning), 0.18)
                        border.color: appTheme.warning
                        border.width: 1
                    }
                    // A thin bar beside the change block the cursor is on.
                    Rectangle { visible: pane.cursor === ln.index; width: 3; height: parent.height; color: appTheme.accent }
                    // Lines a comment quotes.
                    Rectangle {
                        visible: ln.commented
                        anchors.fill: parent
                        color: Qt.alpha(Qt.color(appTheme.accent), 0.10)
                    }
                    // Selected lines.
                    Rectangle {
                        visible: pane.isSelected(ln.index) && !ln.isHeader
                        anchors.fill: parent
                        color: Qt.alpha(Qt.color(appTheme.accent), 0.28)
                    }
                    // Drag over the code to select lines; a click clears the
                    // selection; right-click for Copy and Comment.
                    MouseArea {
                        x: lineText.x
                        width: parent.width - x
                        height: parent.height
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        preventStealing: true
                        cursorShape: Qt.IBeamCursor
                        property bool dragged: false
                        onPressed: (mouse) => {
                            pane.forceActiveFocus()
                            if (mouse.button === Qt.RightButton) {
                                if (!pane.isSelected(ln.index)) { pane.selFrom = ln.index; pane.selTo = ln.index }
                                selectionMenu.popup()
                                return
                            }
                            dragged = false
                            if (mouse.modifiers & Qt.ShiftModifier && pane.hasSelection) pane.selTo = ln.index
                            else { pane.selFrom = ln.index; pane.selTo = ln.index }
                        }
                        onPositionChanged: (mouse) => {
                            if (!(mouse.buttons & Qt.LeftButton)) return
                            const p = mapToItem(list.contentItem, mouse.x, mouse.y)
                            const row = list.indexAt(10, p.y)
                            if (row >= 0 && row !== pane.selTo) { pane.selTo = row; dragged = true }
                            // Near an edge, keep scrolling.
                            const inView = mapToItem(list, mouse.x, mouse.y)
                            if (inView.y < 0) pane.scrollBy(-pane.lineHeight)
                            else if (inView.y > list.height) pane.scrollBy(pane.lineHeight)
                        }
                        onReleased: (mouse) => {
                            // A plain click (no drag) on a single line clears it.
                            if (mouse.button === Qt.LeftButton && !dragged && !(mouse.modifiers & Qt.ShiftModifier))
                                pane.clearSelection()
                        }
                    }
                    // The gutter: click to comment on this line, Shift+click
                    // to extend from the last one clicked.
                    Item {
                        id: gutter
                        width: sign.x + sign.width
                        height: parent.height
                        visible: !ln.isHeader
                        HoverHandler { id: gutterHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler {
                            onTapped: (point) => {
                                const extend = (point.modifiers & Qt.ShiftModifier) && pane.commentAnchor >= 0
                                const from = extend ? pane.commentAnchor : ln.index
                                pane.commentAnchor = ln.index
                                pane.cursor = ln.index
                                pane.forceActiveFocus()
                                pane.openComment(from, ln.index)
                            }
                        }
                        Rectangle {
                            visible: gutterHover.hovered && ln.comments.length === 0
                            x: 2
                            y: Math.round((pane.lineHeight - height) / 2)
                            width: 12
                            height: 12
                            radius: 6
                            color: appTheme.accent
                            Text { anchors.centerIn: parent; text: "+"; color: appTheme.accentForeground; font.pixelSize: 10; font.bold: true }
                        }
                    }
                    // A comment starts here: click to edit it.
                    Rectangle {
                        visible: ln.comments.length > 0
                        x: 2
                        y: Math.round((pane.lineHeight - height) / 2)
                        width: 14
                        height: 12
                        radius: 3
                        color: appTheme.accent
                        Text {
                            anchors.centerIn: parent
                            text: ln.comments.length > 1 ? ln.comments.length : "\u2026"
                            color: appTheme.accentForeground
                            font.pixelSize: 9
                            font.bold: true
                        }
                        HoverHandler { id: iconHover; cursorShape: Qt.PointingHandCursor }
                        // One comment opens; several offer a choice, as on the Mac.
                        TapHandler {
                            onTapped: {
                                if (ln.comments.length === 1) {
                                    pane.openComment(ln.index, ln.index, ln.comments[0])
                                    return
                                }
                                commentPicker.row = ln.index
                                commentPicker.comments = ln.comments
                                commentPicker.popup(parent, 0, parent.height)
                            }
                        }
                        ToolTip.visible: iconHover.hovered
                        ToolTip.delay: 300
                        ToolTip.text: ln.comments.map(c => c.text).join("\n\n")
                    }

                    // Gutter: old and new line numbers.
                    Text {
                        id: oldNo
                        x: 4
                        width: pane.numberWidth
                        height: pane.lineHeight
                        verticalAlignment: Text.AlignVCenter
                        horizontalAlignment: Text.AlignRight
                        text: ln.oldNumber > 0 ? ln.oldNumber : ""
                        color: appTheme.overlay0
                        font.family: pane.mono
                        font.pixelSize: pane.diffSize - 1
                    }
                    Text {
                        id: newNo
                        anchors.left: oldNo.right
                        width: pane.numberWidth
                        height: pane.lineHeight
                        verticalAlignment: Text.AlignVCenter
                        horizontalAlignment: Text.AlignRight
                        text: ln.number > 0 ? ln.number : ""
                        color: appTheme.overlay0
                        font.family: pane.mono
                        font.pixelSize: pane.diffSize - 1
                    }
                    Text {
                        id: sign
                        anchors.left: newNo.right
                        anchors.leftMargin: 8
                        width: Math.round(pane.diffSize * 0.9)
                        height: pane.lineHeight
                        verticalAlignment: Text.AlignVCenter
                        text: ln.isAdded ? "+" : ln.isRemoved ? "−" : ""
                        color: ln.tint
                        font.family: pane.mono
                        font.pixelSize: pane.diffSize
                    }
                    Text {
                        id: lineText
                        anchors.left: sign.right
                        anchors.right: parent.right
                        anchors.rightMargin: 8
                        y: Math.round((pane.lineHeight - pane.textHeight) / 2)
                        wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                        // Changed characters of a paired line get a stronger tint.
                        textFormat: ln.emphasisStart >= 0 ? Text.RichText : Text.PlainText
                        text: {
                            if (ln.rowKind === "separator") return "⋯"
                            const t = pane.detab(ln.text)
                            if (ln.emphasisStart < 0) return t
                            const raw = ln.text
                            const before = pane.escaped(pane.detab(raw.substring(0, ln.emphasisStart)))
                            const mid = pane.escaped(pane.detab(raw.substring(ln.emphasisStart, ln.emphasisStart + ln.emphasisLength)))
                            const after = pane.escaped(pane.detab(raw.substring(ln.emphasisStart + ln.emphasisLength)))
                            const c = ln.tint
                            const bg = "rgba(" + Math.round(c.r * 255) + "," + Math.round(c.g * 255) + ","
                                       + Math.round(c.b * 255) + ",0.35)"
                            return "<span style='white-space:pre-wrap'>" + before + "<span style='background-color:" + bg + "'>"
                                   + mid + "</span>" + after + "</span>"
                        }
                        color: ln.isHeader ? appTheme.overlay0 : appTheme.foreground
                        font.family: pane.mono
                        font.pixelSize: pane.diffSize
                        font.italic: ln.rowKind === "hunk"
                    }
                }
            }

            DelegateChoice {
                roleValue: "more"
                delegate: Rectangle {
                    id: more
                    required property string path
                    required property int remaining
                    width: ListView.view.width
                    height: 28
                    color: moreHover.hovered ? appTheme.surface0 : "transparent"
                    Text {
                        anchors.centerIn: parent
                        text: qsTr("Show %1 more lines").arg(more.remaining)
                        color: appTheme.accent
                        font.pixelSize: 12
                    }
                    HoverHandler { id: moreHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: changes.showFullDiff(more.path) }
                }
            }

            // An image file: the working-tree picture, at most 360 px tall and
            // never wider than the pane, with its type, size, and bytes below.
            DelegateChoice {
                roleValue: "image"
                delegate: Item {
                    id: im
                    required property string text
                    required property url imageUrl
                    required property int imageWidth
                    required property int imageHeight
                    readonly property real fit: Math.min(1, 360 / Math.max(1, imageHeight),
                                                           Math.max(1, width - 24) / Math.max(1, imageWidth))
                    width: ListView.view.width
                    height: 10 + picture.height + 8 + caption.implicitHeight + 10
                    Image {
                        id: picture
                        x: 12
                        y: 10
                        width: Math.max(1, Math.round(im.imageWidth * im.fit))
                        height: Math.max(1, Math.round(im.imageHeight * im.fit))
                        source: im.imageUrl
                        sourceSize.width: width
                        sourceSize.height: height
                        asynchronous: true
                        fillMode: Image.PreserveAspectFit
                        smooth: true
                        mipmap: true
                    }
                    Text {
                        id: caption
                        x: 12
                        anchors.top: picture.bottom
                        anchors.topMargin: 8
                        text: im.text
                        color: appTheme.overlay0
                        font.family: pane.mono
                        font.pixelSize: 11
                    }
                }
            }

            DelegateChoice {
                roleValue: "empty"
                delegate: Item {
                    required property string text
                    width: ListView.view.width
                    height: 30
                    Text {
                        x: 40
                        anchors.verticalCenter: parent.verticalCenter
                        text: parent.text
                        color: appTheme.overlay0
                        font.pixelSize: 12
                        font.italic: true
                    }
                }
            }

            DelegateChoice {
                roleValue: "conflict"
                delegate: Rectangle {
                    id: cf
                    required property string path
                    required property int conflictIndex
                    required property int conflictTotal
                    required property string currentLabel
                    required property string incomingLabel
                    width: ListView.view.width
                    height: 34
                    color: Qt.rgba(appTheme.warning.r, appTheme.warning.g, appTheme.warning.b, 0.08)
                    Row {
                        x: 52
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 8
                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            text: cf.conflictTotal > 1 ? qsTr("Conflict %1/%2").arg(cf.conflictIndex + 1).arg(cf.conflictTotal)
                                                       : qsTr("Conflict")
                            color: appTheme.warning
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }
                        BarButton {
                            label: qsTr("Use %1").arg(cf.currentLabel)
                            onClicked: changes.resolveConflict(cf.path, cf.conflictIndex, 0)
                        }
                        BarButton {
                            label: qsTr("Use %1").arg(cf.incomingLabel)
                            onClicked: changes.resolveConflict(cf.path, cf.conflictIndex, 1)
                        }
                        BarButton {
                            label: qsTr("Use Both")
                            onClicked: changes.resolveConflict(cf.path, cf.conflictIndex, 2)
                        }
                    }
                }
            }

            DelegateChoice {
                roleValue: "resolved"
                delegate: Item {
                    id: rs
                    required property string path
                    width: ListView.view.width
                    height: 40
                    Row {
                        x: 52
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 10
                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("\u2713 All conflicts resolved")
                            color: appTheme.success
                            font.pixelSize: 12
                            font.weight: Font.Medium
                        }
                        BarButton {
                            label: qsTr("Stage (mark resolved)")
                            onClicked: changes.stageResolved(rs.path)
                        }
                    }
                }
            }

            DelegateChoice {
                roleValue: "gap"
                delegate: Item { width: ListView.view.width; height: 12 }
            }
        }
    }

    // A dim veil over a pane that isn't focused, as terminals have.
    Rectangle {
        anchors.fill: parent
        visible: pane.dimmed
        color: appTheme.background
        opacity: 0.25
    }

    Menu {
        id: selectionMenu
        MenuItem { text: qsTr("Copy (Ctrl+C)"); enabled: pane.hasSelection; onTriggered: pane.copySelection() }
        MenuItem { text: qsTr("Comment on Lines (c)"); enabled: pane.hasSelection; onTriggered: pane.commentOnSelection() }
    }

    // --- review comments -------------------------------------------------------------
    Rectangle {
        id: reviewBar
        property var mode: ({ kind: "copy", label: "", agents: [] })
        anchors.bottom: parent.bottom
        width: parent.width
        height: changes.commentCount > 0 ? 40 : 0
        visible: height > 0
        color: appTheme.mantle
        Rectangle { width: parent.width; height: 1; color: appTheme.surface0 }
        // Who would receive them, asked again whenever the bar may be seen.
        function refreshMode() { mode = changes.sendMode() }
        Connections {
            target: changes
            function onCommentsChanged() { reviewBar.refreshMode() }
        }
        Connections {
            target: automation
            function onAgentRowsChanged() { if (reviewBar.visible) reviewBar.refreshMode() }
        }
        Text {
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            text: changes.commentCountText
            color: appTheme.foreground
            font.pixelSize: 12
            font.weight: Font.Medium
        }
        Row {
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8
            BarButton {
                label: qsTr("Discard")
                tip: qsTr("Remove all comments")
                onClicked: changes.discardComments()
            }
            Rectangle {
                id: sendButton
                implicitWidth: sendText.implicitWidth + 20
                implicitHeight: 24
                radius: Math.min(4, appTheme.radius)
                color: appTheme.accent
                Text {
                    id: sendText
                    anchors.centerIn: parent
                    text: reviewBar.mode.label + "  Ctrl+\u21b5"
                    color: appTheme.accentForeground
                    font.pixelSize: 11
                    font.weight: Font.Medium
                }
                HoverHandler { cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: pane.sendComments() }
            }
        }
        Menu {
            id: commentPicker
            property int row: -1
            property var comments: []
            Material.roundedScale: appTheme.radius
            Repeater {
                model: commentPicker.comments
                delegate: MenuItem {
                    required property var modelData
                    text: {
                        const first = modelData.text.split("\n")[0]
                        return first.length > 50 ? first.substring(0, 50) + "…" : first
                    }
                    onTriggered: pane.openComment(commentPicker.row, commentPicker.row, modelData)
                }
            }
        }
        Menu {
            id: agentMenu
            Material.roundedScale: appTheme.radius
            Repeater {
                model: reviewBar.mode.agents
                delegate: MenuItem {
                    required property var modelData
                    text: modelData.label
                    onTriggered: changes.deliverComments(modelData.id)
                }
            }
        }
    }

    // The comment editor, under the lines it is about.
    Popup {
        id: commentEditor
        property int from: -1
        property int to: -1
        property var existing: null
        property string quote: ""
        x: 40
        width: Math.min(560, pane.width - 60)
        padding: 10
        modal: false
        focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        Material.roundedScale: appTheme.radius
        background: Rectangle {
            color: appTheme.mantle
            border.color: appTheme.accent
            radius: Math.min(6, appTheme.radius)
        }
        function show(a, b, q, e) {
            from = Math.min(a, b)
            to = Math.max(a, b)
            quote = q
            existing = e
            commentText.text = e ? e.text : ""
            // Below the last line when it is on screen, else at the top.
            const item = list.itemAtIndex(to)
            const below = item ? item.mapToItem(pane, 0, item.height).y : list.y + 8
            y = Math.min(below + 2, pane.height - implicitHeight - 8)
            open()
            commentText.forceActiveFocus()
        }
        function save() {
            if (existing) changes.updateComment(existing.id, commentText.text)
            else changes.addComment(from, to, commentText.text)
            close()
        }
        onClosed: pane.forceActiveFocus()

        contentItem: Column {
            spacing: 8
            Text {
                width: parent.width
                text: commentEditor.quote
                color: appTheme.overlay0
                font.family: pane.mono
                font.pixelSize: 11
                maximumLineCount: 4
                elide: Text.ElideRight
                wrapMode: Text.NoWrap
            }
            Rectangle {
                width: parent.width
                height: 70
                radius: Math.min(4, appTheme.radius)
                color: appTheme.background
                border.color: commentText.activeFocus ? appTheme.accent : appTheme.surface0
                ScrollView {
                    anchors.fill: parent
                    anchors.margins: 1
                    TextArea {
                        id: commentText
                        wrapMode: TextEdit.Wrap
                        color: appTheme.foreground
                        selectionColor: appTheme.accent
                        selectedTextColor: appTheme.accentForeground
                        font.pixelSize: 12
                        leftPadding: 6
                        rightPadding: 6
                        topPadding: 4
                        bottomPadding: 4
                        background: null
                        Text {
                            x: commentText.leftPadding
                            y: commentText.topPadding
                            visible: commentText.text.length === 0 && !commentText.preeditText
                            text: qsTr("Comment for the agent (Ctrl+Enter to save)")
                            color: appTheme.overlay0
                            font: commentText.font
                        }
                        Keys.onPressed: (event) => {
                            if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                                    && (event.modifiers & Qt.ControlModifier)) {
                                commentEditor.save()
                                event.accepted = true
                            }
                        }
                    }
                }
            }
            Row {
                anchors.right: parent.right
                spacing: 8
                BarButton {
                    visible: commentEditor.existing !== null
                    label: qsTr("Delete")
                    onClicked: { changes.deleteComment(commentEditor.existing.id); commentEditor.close() }
                }
                BarButton { label: qsTr("Cancel"); onClicked: commentEditor.close() }
                BarButton {
                    label: commentEditor.existing ? qsTr("Save") : qsTr("Comment")
                    enabled: commentText.text.trim().length > 0
                    onClicked: commentEditor.save()
                }
            }
        }
    }

    // --- dialogs ---------------------------------------------------------------------
    PullRequestDialog { id: prDialog }

    ThemedDialog {
        id: rewindDialog
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        implicitWidth: Math.min(460, (parent ? parent.width : 520) - 80)
        Material.roundedScale: appTheme.radius
        property string message: ""
        function ask() {
            const c = changes.rewindConfirmation()
            title = c.title
            message = c.message
            notify.checked = true
            open()
        }
        Column {
            width: rewindDialog.availableWidth
            spacing: 12
            Label {
                width: parent.width
                text: rewindDialog.message
                wrapMode: Text.WordWrap
            }
            CheckBox {
                id: notify
                text: qsTr("Notify the agent")
                checked: true
            }
        }
        footer: DialogButtonBox {
            Button { text: qsTr("Cancel"); flat: true; DialogButtonBox.buttonRole: DialogButtonBox.RejectRole }
            Button {
                text: qsTr("Rewind")
                flat: true
                Material.foreground: appTheme.error
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
        onAccepted: changes.rewind(notify.checked)
        onClosed: pane.forceActiveFocus()
    }

    ThemedDialog {
        id: failure
        property string text: ""
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        standardButtons: Dialog.Ok
        implicitWidth: Math.min(460, (parent ? parent.width : 520) - 80)
        Material.roundedScale: appTheme.radius
        Label { width: failure.availableWidth; text: failure.text; wrapMode: Text.WordWrap }
        onClosed: pane.forceActiveFocus()
    }
}
