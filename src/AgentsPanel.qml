import QtQuick
import QtQuick.Controls
import "AgentColors.js" as AgentColors

// The Agents panel: edits waiting for review on top, then the inbox, one row
// per agent session (in a pane, or headless in cortlandd), sorted by what
// needs you: asking, approval waiting, failed, done, working. A task's
// workers sit under their lead, indented on a thin tree line in compact rows
// named for the worker; a group ranks by its most urgent member. A row shows
// its name, a live one-line status, the task (on the lead), repo and branch,
// what it last said, cost, turns and time running, the files its last turn
// changed (a link to them) and a context bar; a worker row keeps only a thin
// context bar of those. A hollow dot marks a worker with no pane. A click or
// Enter brings the agent into the main area at full size: its pane, or for a
// headless worker the agent view (Main.qml), which detaches again when you
// leave it; Ctrl+Enter keeps a headless worker in a tab of its own. The proof
// of panes that have closed (keptproof.h): a task's worker's is a line on its
// lead's row, any other a row below the agents saying where it came from. A
// click opens its proof card, Dismiss (or Delete) removes it. A session total
// sits at the bottom.
Rectangle {
    id: panel
    color: appTheme.mantle
    // A commit or rewind made while the panel was hidden changes the counts.
    onVisibleChanged: if (visible) { turnTracker.recomputeStopped(); riskCenter.recheckAll() }

    signal activated(string paneId)

    function bucketColor(bucket) {
        appTheme.foreground  // palette() isn't a property: follow theme changes
        return AgentColors.bucket(appTheme, bucket)
    }
    function contextColor(fraction) {
        if (fraction < 0.6) return appTheme.success
        if (fraction < 0.85) return appTheme.warning
        return appTheme.error
    }

    // A row with a pane goes to it; a headless one shows in the agent view,
    // or with `keep` opens in a tab of its own.
    function openAgent(row, keep) {
        if (!row || !row.paneId) return
        list.selectedPane = row.paneId
        // Kept proof (its pane has closed): its proof card is all there is.
        if (row.kept) {
            win.showProof(row.paneId)
            return
        }
        proofCard.close()
        if (row.headless) {
            if (keep) win.openHeadlessSession(row.paneId)
            else win.showAgentView(row.paneId)
        } else {
            activated(row.paneId)
        }
    }
    // `kept`: a kept proof's row, or its line on its lead's.
    function dismissKept(kept) {
        if (proofCard.paneId === kept.paneId) proofCard.close()
        automation.dismissKeptProof(kept.keptId)
    }
    // Keys go to the inbox, with the agent that most needs you selected.
    function focusInbox() {
        if (list.selectedPane.length === 0 && list.count > 0) list.select(0)
        list.forceActiveFocus()
    }

    // Edits waiting for review, oldest first.
    Column {
        id: review
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        topPadding: approvals.count > 0 ? 10 : 0
        bottomPadding: approvals.count > 0 ? 6 : 0
        spacing: 6
        Text {
            visible: approvals.count > 0
            text: qsTr("Pending approvals").toLocaleUpperCase(Qt.locale())
            color: appTheme.overlay0
            font.pixelSize: Math.round(10 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }
        Repeater {
            model: approvals.pending
            delegate: ApprovalCard {
                required property var modelData
                request: modelData
                width: review.width
            }
        }
    }

    // Step 4c (decision 5): sessions another attached window opened. They
    // are listed here and open as a tab only when asked. Empty, and so
    // invisible, with one window.
    Column {
        id: elsewhere
        anchors.top: review.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        readonly property var sessions: multiWindow.openedElsewhere
        topPadding: sessions.length > 0 ? 10 : 0
        bottomPadding: sessions.length > 0 ? 6 : 0
        spacing: 2
        Text {
            visible: elsewhere.sessions.length > 0
            text: qsTr("Open in another window").toLocaleUpperCase(Qt.locale())
            color: appTheme.overlay0
            font.pixelSize: Math.round(10 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }
        Repeater {
            model: elsewhere.sessions
            delegate: Item {
                id: elsewhereRow
                required property var modelData
                width: elsewhere.width
                height: elsewhereLabel.implicitHeight + 8
                Rectangle {
                    anchors.fill: parent
                    visible: elsewhereHover.hovered
                    radius: Math.min(4, appTheme.radius)
                    color: Qt.rgba(1, 1, 1, 0.04)
                }
                Text {
                    id: elsewhereLabel
                    x: 2
                    anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - openLabel.implicitWidth - 12
                    text: elsewhereRow.modelData.label
                    color: appTheme.subtext0
                    font.pixelSize: Math.round(12 * config.sidebarTextScale)
                    elide: Text.ElideRight
                }
                Text {
                    id: openLabel
                    anchors.right: parent.right
                    anchors.rightMargin: 4
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("Open here")
                    color: elsewhereHover.hovered ? appTheme.accent : appTheme.overlay0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                }
                HoverHandler { id: elsewhereHover; cursorShape: Qt.PointingHandCursor }
                ToolTip.visible: elsewhereHover.hovered && (elsewhereRow.modelData.cwd || "").length > 0
                ToolTip.delay: 600
                ToolTip.text: elsewhereRow.modelData.cwd || ""
                TapHandler { onTapped: win.openElsewhereSession(elsewhereRow.modelData.sessionId) }
            }
        }
    }

    // The inbox. Up/Down select (a lead's kept proofs after its row, one by
    // one), Enter opens, Delete dismisses kept proof, Ctrl+Enter keeps a headless
    // worker in a tab, W opens its warnings, Esc closes the agent view (or clears the selection).
    ListView {
        id: list
        objectName: "agentList"
        anchors.top: elsewhere.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: footer.visible ? footer.top : parent.bottom
        clip: true
        spacing: 2
        // Updated in place by pane id, so a refresh or a selection never
        // recreates the delegates (agentinbox.h).
        model: automation.inboxModel
        boundsBehavior: Flickable.StopAtBounds
        // Selection is by pane id (selectedPane), so it follows its agent
        // when the inbox re-sorts; currentIndex only tracks it for scrolling.
        keyNavigationEnabled: false
        activeFocusOnTab: true
        highlightFollowsCurrentItem: false
        currentIndex: -1
        property string selectedPane: ""
        function selectedRow() {
            const row = automation.inboxModel.find(selectedPane)
            return row.paneId ? row : null
        }
        onSelectedPaneChanged: syncIndex()
        onCountChanged: Qt.callLater(syncIndex)
        function syncIndex() {
            const i = automation.inboxModel.holderOf(selectedPane)
            if (i < 0 && selectedPane.length > 0) selectedPane = ""
            if (currentIndex !== i) currentIndex = i
            if (i < 0) return
            positionViewAtIndex(i, ListView.Contain)
            // A kept proof's line can be out of sight on a row taller than the list.
            const line = itemAtIndex(i) ? itemAtIndex(i).keptLine(selectedPane) : null
            if (!line) return
            const y = line.mapToItem(contentItem, 0, 0).y
            if (y < contentY) contentY = y
            else if (y + line.height > contentY + height) contentY = y + line.height - height
        }
        // A kept proof's line goes, or becomes a row of its own, without the
        // number of rows changing. This never scrolls.
        function dropGone() {
            const i = automation.inboxModel.holderOf(selectedPane)
            if (i < 0 && selectedPane.length > 0) selectedPane = ""
            else if (currentIndex !== i) currentIndex = i
        }
        Connections {
            target: automation.inboxModel
            function onDataChanged() { Qt.callLater(list.dropGone) }
        }
        function select(index) {
            const row = automation.inboxModel.get(index)
            if (row.paneId) selectedPane = row.paneId
            forceActiveFocus()
        }

        Keys.onPressed: (event) => {
            if (event.key === Qt.Key_Down || event.key === Qt.Key_Up) {
                const next = automation.inboxModel.step(list.selectedPane, event.key === Qt.Key_Down ? 1 : -1)
                if (next.length > 0) list.selectedPane = next
                event.accepted = true
                return
            }
            if (event.key === Qt.Key_Escape) {
                if (win.agentViewTabId.length > 0) {
                    win.closeAgentView(true)
                    // The tab shown in its place takes the keys as it comes
                    // back; they stay here.
                    Qt.callLater(list.forceActiveFocus)
                }
                else list.selectedPane = ""
                event.accepted = true
                return
            }
            const row = list.selectedRow()
            if (!row) return
            if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                panel.openAgent(row, (event.modifiers & Qt.ControlModifier) !== 0)
                event.accepted = true
            } else if (event.key === Qt.Key_Delete && row.kept) {
                // From a line on a lead's row, back to that row.
                const lead = automation.inboxModel.get(automation.inboxModel.holderOf(row.paneId))
                panel.dismissKept(row)
                if (lead.paneId !== row.paneId) list.selectedPane = lead.paneId
                event.accepted = true
            } else if (event.key === Qt.Key_W && event.modifiers === Qt.NoModifier && row.risk) {
                win.showRisks(row.paneId, row.title)
                event.accepted = true
            }
        }

        delegate: Item {
            id: rowItem
            required property var row
            required property string paneId
            required property int index
            readonly property bool selected: list.selectedPane === paneId
            // The proof its task's workers left (keptproof.h), newest first.
            readonly property var keptProofs: row.keptProofs || []
            // The line showing the kept proof `id`, or null.
            function keptLine(id) {
                for (let i = 0; i < keptLines.count; ++i) {
                    const line = keptLines.itemAt(i)
                    if (line && line.kept.paneId === id) return line
                }
                return null
            }
            readonly property bool active: row.viewing
                                           || (!row.headless && win.currentGrid !== null
                                               && win.currentGrid.tabId === row.tabId)
            // The agent you're working with: in the focused pane of the
            // current tab (or shown in the main area), so it stands out as
            // you cycle tabs; others on the tab keep the faint tint.
            readonly property bool current: row.viewing
                                            || (!row.headless && win.currentGrid !== null
                                                && win.currentGrid.tabId === row.tabId
                                                && win.currentGrid.activePane === paneId)
            readonly property color tone: panel.bucketColor(row.bucketName)
            // A worker under its lead: indented, compact.
            readonly property bool nested: (row.depth || 0) > 0
            // A task's worker says less than its lead, which has the rest. A
            // queue worker says all it would on its own: its lead's row doesn't
            // have it, and may be in another repository.
            readonly property bool compact: nested && !row.queueWorker
            readonly property real indent: nested ? 16 : 0
            // The tree line runs down from the lead's dot, at its centre.
            readonly property real treeX: 10 + dot.implicitWidth / 2
            readonly property color treeColor: Qt.rgba(appTheme.overlay0.r, appTheme.overlay0.g,
                                                       appTheme.overlay0.b, 0.45)
            width: list.width
            height: column.y + column.implicitHeight + (nested ? 5 : 8)

            Rectangle {
                anchors.fill: parent
                visible: rowItem.selected || rowItem.active || rowHover.hovered
                color: rowItem.selected || rowItem.current ? Qt.rgba(1, 1, 1, 0.07) : Qt.rgba(1, 1, 1, 0.035)
            }
            Rectangle {
                objectName: "agentRowMarker"
                visible: rowItem.selected || rowItem.current
                x: 2
                y: 6
                width: 2
                height: parent.height - 12
                radius: 1
                // Selected: its state's colour; the current agent: the theme's.
                color: rowItem.selected ? Qt.rgba(rowItem.tone.r, rowItem.tone.g, rowItem.tone.b, 0.8)
                                        : Qt.rgba(appTheme.accent.r, appTheme.accent.g, appTheme.accent.b, 0.7)
            }

            // The tree: down from a lead's dot to its first worker, through
            // each worker (spanning the gap between rows), and ending at the
            // last one's dot with a short tick into each.
            Rectangle {
                visible: !rowItem.nested && (rowItem.row.children || 0) > 0
                x: rowItem.treeX
                y: dot.y + dot.implicitHeight
                width: 1
                height: rowItem.height - y
                color: rowItem.treeColor
            }
            Rectangle {
                visible: rowItem.nested
                x: rowItem.treeX
                y: -list.spacing
                width: 1
                height: (rowItem.row.groupLast ? dot.y + dot.implicitHeight / 2 : rowItem.height) - y
                color: rowItem.treeColor
            }
            Rectangle {
                visible: rowItem.nested
                x: rowItem.treeX
                y: dot.y + Math.round(dot.implicitHeight / 2)
                width: dot.x - x - 2
                height: 1
                color: rowItem.treeColor
            }

            HoverHandler { id: rowHover; cursorShape: Qt.PointingHandCursor }
            TapHandler {
                acceptedButtons: Qt.LeftButton
                gesturePolicy: TapHandler.ReleaseWithinBounds
                onTapped: panel.openAgent(rowItem.row, false)
            }

            Text {
                id: dot
                x: 10 + rowItem.indent
                y: rowItem.nested ? 5 : 7
                // Hollow for a worker with no pane; a tick for kept proof.
                text: rowItem.row.kept ? "✓" : rowItem.row.headless ? "○" : "●"
                color: rowItem.tone
                font.pixelSize: Math.round((rowItem.nested ? 9 : 10) * config.sidebarTextScale)
            }

            Column {
                id: column
                anchors.left: dot.right
                anchors.leftMargin: 7
                anchors.right: parent.right
                anchors.rightMargin: 8
                y: rowItem.nested ? 3 : 5
                spacing: rowItem.nested ? 1 : 2

                // Its name, with the time it has been running.
                Item {
                    width: parent.width
                    height: titleText.implicitHeight
                    Text {
                        id: titleText
                        width: parent.width - runningText.implicitWidth - pills.width - 10
                        text: rowItem.row.title
                        color: appTheme.foreground
                        font.pixelSize: Math.round((rowItem.nested ? 12 : 13) * config.sidebarTextScale)
                        font.weight: Font.Medium
                        elide: Text.ElideRight
                    }
                    Row {
                        id: pills
                        anchors.right: runningText.left
                        anchors.rightMargin: 6
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 4
                        Repeater {
                            model: !rowItem.row.sandboxed ? []
                                   : [rowItem.row.network === "offline" ? qsTr("Sandboxed · offline")
                                      : rowItem.row.network === "listed" ? qsTr("Sandboxed · hosts") : qsTr("Sandboxed · open")]
                            delegate: Rectangle {
                                required property string modelData
                                width: pillLabel.implicitWidth + 10
                                height: pillLabel.implicitHeight + 2
                                radius: height / 2
                                color: "transparent"
                                border.width: 1
                                border.color: Qt.rgba(appTheme.accent.r, appTheme.accent.g, appTheme.accent.b, 0.45)
                                Text {
                                    id: pillLabel
                                    anchors.centerIn: parent
                                    text: parent.modelData
                                    color: appTheme.accent
                                    font.pixelSize: Math.round(9 * config.sidebarTextScale)
                                    font.weight: Font.Medium
                                }
                            }
                        }
                    }
                    // Its time running; on kept proof, Dismiss.
                    Text {
                        id: runningText
                        objectName: rowItem.row.kept ? "dismissKept" : "runningText"
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: rowItem.row.kept ? qsTr("Dismiss") : (rowItem.row.running || "")
                        color: rowItem.row.kept && dismissHover.hovered ? appTheme.accent : appTheme.overlay0
                        font.pixelSize: Math.round(10 * config.sidebarTextScale)
                        font.underline: rowItem.row.kept === true && dismissHover.hovered
                        font.features: { "tnum": 1 }
                        // Takes the tap, so the row's own handler doesn't fire
                        // too. On an Item: a Text lets the list have it instead.
                        Item {
                            anchors.fill: parent
                            visible: rowItem.row.kept === true
                            HoverHandler { id: dismissHover; cursorShape: Qt.PointingHandCursor }
                            TapHandler {
                                gesturePolicy: TapHandler.ReleaseWithinBounds
                                onTapped: panel.dismissKept(rowItem.row)
                            }
                        }
                    }
                }
                // Where kept proof came from: its task's title, or the agent
                // and tab. Nothing for one kept before those were recorded.
                Text {
                    objectName: "keptFrom"
                    visible: rowItem.row.kept === true && text.length > 0
                    width: parent.width
                    text: rowItem.row.from || ""
                    textFormat: Text.PlainText
                    color: appTheme.subtext0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    elide: Text.ElideRight
                }
                // The live one-line status: what it's doing when it says
                // ("Running tests · 6m"), else its state. Then the task: once,
                // on its lead (or on a worker that isn't compact).
                Text {
                    width: parent.width
                    text: rowItem.row.status
                          + (rowItem.row.task && !rowItem.row.taskSaid && !rowItem.compact && !rowItem.row.kept ? "  ·  " + rowItem.row.task : "")
                    color: rowItem.tone
                    font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                    elide: Text.ElideRight
                }
                // What it's for, when Cortland knows: "Fixing sswvc · <title>",
                // "Leads qczcd · its worker is running tests · 6m".
                Text {
                    objectName: "workFor"
                    visible: text.length > 0
                    width: parent.width
                    text: rowItem.row.workFor || ""
                    textFormat: Text.PlainText
                    color: appTheme.subtext0
                    font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                    font.features: { "tnum": 1 }
                    elide: Text.ElideRight
                    HoverHandler { id: workForHover }
                    ToolTip.visible: workForHover.hovered && truncated
                    ToolTip.delay: 600
                    ToolTip.text: text
                }
                // Repo and branch, and what it has cost; a worker keeps only
                // its branch and cost.
                Text {
                    readonly property string where: [rowItem.row.repo || "", rowItem.row.branch || ""]
                                                    .filter(t => t.length > 0).join(" ⎇ ")
                    visible: text.length > 0
                    width: parent.width
                    // Turns so far follow the cost, except on a compact worker row.
                    readonly property string usage: [rowItem.row.cost || "",
                                                     rowItem.compact || rowItem.row.turns === undefined
                                                         ? "" : rowItem.row.turns + "t"]
                                                    .filter(t => t.length > 0).join(" · ")
                    text: [rowItem.compact ? (rowItem.row.branch ? "⎇ " + rowItem.row.branch : "") : where,
                           usage].filter(t => t.length > 0).join("  ·  ")
                    color: appTheme.subtext0
                    font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                    font.features: { "tnum": 1 }
                    elide: Text.ElideRight
                }
                // What it last said.
                Text {
                    visible: (rowItem.row.lastReply || "").length > 0
                    width: parent.width
                    text: "“" + (rowItem.row.lastReply || "") + "”"
                    color: appTheme.overlay0
                    font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                    font.italic: true
                    elide: Text.ElideRight
                }
                // Proof (proof.h): a line ("Fixed RSS dates · checks passed"),
                // or, when Cortland calls for a card, "Proof ready" with the
                // summary and each part as plain text. Either opens the proof
                // card (ProofCardView) in the main area.
                Text {
                    objectName: "proofLine"
                    visible: rowItem.row.proofLevel === "line"
                    width: parent.width
                    text: rowItem.row.proofLine || ""
                    textFormat: Text.PlainText
                    color: proofLineHover.hovered ? appTheme.accent : appTheme.subtext0
                    font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                    font.underline: proofLineHover.hovered
                    elide: Text.ElideRight
                    HoverHandler { id: proofLineHover; cursorShape: Qt.PointingHandCursor }
                    // Takes the tap, so the row's own handler doesn't fire
                    // too. On an Item: a Text lets the list have it instead.
                    Item {
                        anchors.fill: parent
                        TapHandler {
                            gesturePolicy: TapHandler.ReleaseWithinBounds
                            onTapped: {
                                list.selectedPane = rowItem.paneId
                                win.showProof(rowItem.paneId)
                            }
                        }
                    }
                }
                Column {
                    objectName: "proofCard"
                    visible: rowItem.row.proofLevel === "card"
                    width: parent.width
                    spacing: 1
                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                    TapHandler {
                        gesturePolicy: TapHandler.ReleaseWithinBounds
                        onTapped: {
                            list.selectedPane = rowItem.paneId
                            win.showProof(rowItem.paneId)
                        }
                    }
                    Text {
                        width: parent.width
                        text: rowItem.row.proofTitle || ""
                        textFormat: Text.PlainText
                        color: appTheme.accent
                        font.bold: true
                        font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                        elide: Text.ElideRight
                        HoverHandler { id: proofHover }
                        ToolTip.visible: proofHover.hovered && (rowItem.row.proofWhy || "").length > 0
                        ToolTip.delay: 600
                        ToolTip.text: rowItem.row.proofWhy || ""
                    }
                    Text {
                        width: parent.width
                        text: rowItem.row.proofText || ""
                        textFormat: Text.PlainText
                        color: appTheme.subtext0
                        font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                        wrapMode: Text.Wrap
                        maximumLineCount: 12
                        elide: Text.ElideRight
                    }
                }
                // "N files changed" by its agent this turn: opens the turn.
                // Not on a compact worker row.
                Text {
                    id: filesLine
                    readonly property var files: rowItem.compact || rowItem.row.headless
                                                 ? ({ count: 0 })
                                                 : (turnTracker.changedFilesTick,
                                                    turnTracker.rowFiles([rowItem.paneId]))
                    // Its checks (verify.h), after the count: "1 check failed"
                    // in red, "checks running" in amber, "checks passed" in the
                    // line's own muted colour.
                    // None when cortlandd checks it: checksLine has those.
                    readonly property string checks: rowItem.row.checksText ? "" : verifyModel.paneChecks[rowItem.paneId] || ""
                    readonly property int failedCount: {
                        if (checks !== "failed" || !files.repositoryRoot) return 0
                        const vs = (verifyModel.revision, verifyModel.stateFor(files.repositoryRoot))
                        return vs.pane === rowItem.paneId ? (vs.failed || 0) : 0
                    }
                    visible: files.count > 0
                    width: parent.width
                    textFormat: Text.StyledText
                    objectName: "filesLine"
                    text: (files.count === 1 ? qsTr("1 file changed") : qsTr("%1 files changed").arg(files.count))
                          + (checks === "failed" ? "  ·  <font color='" + appTheme.error + "'>"
                                                   + (failedCount === 1 ? qsTr("1 check failed")
                                                      : failedCount > 1 ? qsTr("%1 checks failed").arg(failedCount)
                                                      : qsTr("checks failed")) + "</font>"
                             : checks === "running" ? "  ·  <font color='" + appTheme.warning + "'>" + qsTr("checks running") + "</font>"
                             : checks === "passed" ? "  ·  " + qsTr("checks passed") : "")
                    color: filesHover.hovered ? appTheme.accent : appTheme.overlay0
                    font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                    font.features: { "tnum": 1 }
                    elide: Text.ElideRight
                    // Takes the tap, so the row's own handler doesn't fire too.
                    // On an Item: a Text lets the list have it instead.
                    Item {
                        anchors.fill: parent
                        HoverHandler { id: filesHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler {
                            gesturePolicy: TapHandler.ReleaseWithinBounds
                            onTapped: win.openChanges(filesLine.files.repositoryRoot,
                                                      { followedPane: filesLine.files.paneId })
                        }
                    }
                }
                // A headless or queue worker's checks, which cortlandd runs: their result,
                // or what keeps them from running.
                Text {
                    id: checksLine
                    readonly property bool asks: rowItem.row.checks === "approval"
                    visible: (rowItem.row.checksText || "").length > 0
                    width: Math.min(implicitWidth, parent.width)
                    text: rowItem.row.checksText || ""
                    color: rowItem.row.checks === "failed" || rowItem.row.checks === "error" ? appTheme.error
                           : rowItem.row.checks === "running" || rowItem.row.checks === "fixing" || asks ? appTheme.warning
                           : appTheme.overlay0
                    font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                    font.underline: asks && checksHover.hovered
                    elide: Text.ElideRight
                    HoverHandler { id: checksHover; cursorShape: checksLine.asks ? Qt.PointingHandCursor : Qt.ArrowCursor }
                    ToolTip.visible: checksHover.hovered && (rowItem.row.checksReason || "").length > 0
                    ToolTip.delay: 600
                    ToolTip.text: rowItem.row.checksReason || ""
                    // Asks about the verify.toml; cortlandd runs the checks
                    // once it's allowed.
                    TapHandler {
                        enabled: checksLine.asks
                        gesturePolicy: TapHandler.ReleaseWithinBounds
                        onTapped: verifyModel.review(rowItem.row.checksRoot, true)
                    }
                }
                // The most serious risky change it made, of those not ignored
                // (riskcenter.h): opens them all.
                Item {
                    visible: (rowItem.row.risk || "").length > 0
                    width: parent.width
                    height: riskText.implicitHeight
                    Text {
                        id: riskText
                        objectName: "riskLine"
                        width: Math.min(implicitWidth, parent.width - (riskMore.text.length > 0 ? riskMore.implicitWidth + 6 : 0))
                        text: "⚠ " + (rowItem.row.risk || "")
                        textFormat: Text.PlainText
                        color: rowItem.row.riskCounts ? appTheme.error : appTheme.warning
                        font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                        font.underline: riskHover.hovered
                        elide: Text.ElideRight
                    }
                    Text {
                        id: riskMore
                        anchors.left: riskText.right
                        anchors.leftMargin: 6
                        anchors.baseline: riskText.baseline
                        text: rowItem.row.riskMore || ""
                        color: riskText.color
                        font: riskText.font
                    }
                    HoverHandler { id: riskHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler {
                        gesturePolicy: TapHandler.ReleaseWithinBounds
                        onTapped: {
                            list.selectedPane = rowItem.paneId
                            win.showRisks(rowItem.paneId, rowItem.row.title)
                        }
                    }
                }
                // How full the context window is; a thin bar on a worker row.
                Item {
                    id: contextBar
                    visible: rowItem.row.contextFraction !== undefined
                    readonly property real fraction: rowItem.row.contextFraction || 0
                    width: parent.width - 2
                    height: rowItem.nested ? 4 : 9
                    Rectangle {
                        y: rowItem.nested ? 2 : 5
                        width: parent.width
                        height: rowItem.nested ? 2 : 4
                        radius: height / 2
                        color: Qt.rgba(appTheme.surface1.r, appTheme.surface1.g, appTheme.surface1.b, 0.6)
                        Rectangle {
                            width: parent.width * Math.max(0.02, contextBar.fraction)
                            height: parent.height
                            radius: height / 2
                            color: panel.contextColor(contextBar.fraction)
                        }
                    }
                    HoverHandler { id: barHover }
                    ToolTip.visible: barHover.hovered
                    ToolTip.delay: 600
                    ToolTip.text: rowItem.row.contextTooltip || ""
                }
                // Proof its task's closed workers left, one line each: a click
                // opens it, Dismiss removes that one.
                Repeater {
                    id: keptLines
                    // By number, so a row that updates keeps its lines, and a
                    // press on one.
                    model: rowItem.keptProofs.length
                    delegate: Item {
                        id: keptLine
                        objectName: "keptLine"
                        required property int index
                        readonly property var kept: rowItem.keptProofs[index] || ({})
                        readonly property bool selected: kept.paneId !== undefined && list.selectedPane === kept.paneId
                        // What a press began on: a newer proof can move this
                        // line on to another before the release.
                        property string pressed: ""
                        width: column.width
                        height: keptText.implicitHeight + 4
                        Rectangle {
                            anchors.fill: parent
                            anchors.leftMargin: -4
                            anchors.rightMargin: -4
                            visible: keptLine.selected || keptHover.hovered
                            radius: Math.min(4, appTheme.radius)
                            color: Qt.rgba(1, 1, 1, keptLine.selected ? 0.1 : 0.04)
                        }
                        Text {
                            id: keptText
                            objectName: "keptText"
                            anchors.verticalCenter: parent.verticalCenter
                            width: parent.width - keptDismiss.implicitWidth - 8
                            text: "✓ " + (keptLine.kept.label || "")
                            textFormat: Text.PlainText
                            color: keptHover.hovered && !keptDismissHover.hovered ? appTheme.accent : appTheme.subtext0
                            font.pixelSize: Math.round((rowItem.nested ? 10 : 11) * config.sidebarTextScale)
                            elide: Text.ElideRight
                        }
                        HoverHandler { id: keptHover; cursorShape: Qt.PointingHandCursor }
                        ToolTip.visible: keptHover.hovered && !keptDismissHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: (keptLine.kept.label || "") + "\n" + (keptLine.kept.status || "")
                        // Takes the tap, so the row's own handler doesn't fire too.
                        TapHandler {
                            gesturePolicy: TapHandler.ReleaseWithinBounds
                            onPressedChanged: if (pressed) keptLine.pressed = keptLine.kept.paneId || ""
                            onTapped: {
                                if (keptLine.pressed !== keptLine.kept.paneId) return
                                list.selectedPane = keptLine.kept.paneId
                                panel.openAgent(keptLine.kept, false)
                            }
                        }
                        // An Item: a Text lets the list have the tap instead.
                        Item {
                            id: keptDismiss
                            objectName: "dismissKeptLine"
                            anchors.right: parent.right
                            implicitWidth: keptDismissText.implicitWidth
                            height: parent.height
                            Text {
                                id: keptDismissText
                                anchors.verticalCenter: parent.verticalCenter
                                text: qsTr("Dismiss")
                                color: keptDismissHover.hovered ? appTheme.accent : appTheme.overlay0
                                font.pixelSize: Math.round(10 * config.sidebarTextScale)
                                font.underline: keptDismissHover.hovered
                            }
                            HoverHandler { id: keptDismissHover; cursorShape: Qt.PointingHandCursor }
                            TapHandler {
                                gesturePolicy: TapHandler.ReleaseWithinBounds
                                onPressedChanged: if (pressed) keptLine.pressed = keptLine.kept.paneId || ""
                                onTapped: if (keptLine.pressed === keptLine.kept.paneId) panel.dismissKept(keptLine.kept)
                            }
                        }
                    }
                }
            }
        }

        Text {
            visible: list.count === 0 && approvals.count === 0 && elsewhere.sessions.length === 0
            anchors.horizontalCenter: parent.horizontalCenter
            y: 40
            width: parent.width - 24
            horizontalAlignment: Text.AlignHCenter
            text: qsTr("No agent activity.\nAgents in panes, and workers started\nwith no pane, appear here.")
            color: appTheme.overlay0
            font.pixelSize: Math.round(12 * config.sidebarTextScale)
            wrapMode: Text.WordWrap
        }
    }

    // What the whole session has cost so far.
    Item {
        id: footer
        visible: automation.sessionTotals.text !== undefined
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: visible ? 1 + 7 + totals.implicitHeight + 8 : 0
        Rectangle {
            width: parent.width
            height: 1
            color: appTheme.surface1
        }
        Text {
            id: totals
            x: 12
            y: 8
            width: parent.width - 24
            text: automation.sessionTotals.text || ""
            color: appTheme.foreground
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            font.weight: Font.Medium
            font.features: { "tnum": 1 }
            elide: Text.ElideRight
            HoverHandler { id: totalsHover }
            ToolTip.visible: totalsHover.hovered && (automation.sessionTotals.tooltip || "").length > 0
            ToolTip.delay: 600
            ToolTip.text: automation.sessionTotals.tooltip || ""
        }
    }
}
