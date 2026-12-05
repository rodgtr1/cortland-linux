import QtQuick
import QtQuick.Controls

// The Agents panel: edits waiting for review on top, then the inbox, one row
// per agent session (in a pane, or headless in cortlandd), sorted by what
// needs you: asking, approval waiting, failed, done, working. Each row shows
// its task or role, repo and branch, a live one-line status, what it last
// said, cost and time running. A click or Enter brings the agent into the
// main area at full size: its pane, or for a headless worker the agent view
// (Main.qml), which detaches again when you leave it; Ctrl+Enter keeps a
// headless worker in a tab of its own. A session total sits at the bottom.
Rectangle {
    id: panel
    color: appTheme.mantle
    // A commit or rewind made while the panel was hidden changes the counts.
    onVisibleChanged: if (visible) turnTracker.recomputeStopped()

    signal activated(string paneId)

    function bucketColor(bucket) {
        if (bucket === "asking") return appTheme.success
        if (bucket === "approval") return appTheme.palette(4)
        if (bucket === "failed") return appTheme.error
        if (bucket === "done") return appTheme.accent
        if (bucket === "working") return appTheme.warning
        return appTheme.overlay0
    }

    // A row with a pane goes to it; a headless one shows in the agent view,
    // or with `keep` opens in a tab of its own.
    function openAgent(row, keep) {
        if (!row || !row.paneId) return
        list.selectedPane = row.paneId
        if (row.headless) {
            if (keep) win.openHeadlessSession(row.paneId)
            else win.showAgentView(row.paneId)
        } else {
            activated(row.paneId)
        }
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

    // The inbox. Up/Down select, Enter opens, Ctrl+Enter keeps a headless
    // worker in a tab, Esc closes the agent view (or clears the selection).
    ListView {
        id: list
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
            const i = automation.inboxModel.indexOf(selectedPane)
            return i >= 0 ? automation.inboxModel.get(i) : null
        }
        onSelectedPaneChanged: syncIndex()
        onCountChanged: Qt.callLater(syncIndex)
        function syncIndex() {
            const i = automation.inboxModel.indexOf(selectedPane)
            if (i < 0 && selectedPane.length > 0) selectedPane = ""
            if (currentIndex !== i) currentIndex = i
            if (i >= 0) positionViewAtIndex(i, ListView.Contain)
        }
        function select(index) {
            const row = automation.inboxModel.get(index)
            if (row.paneId) selectedPane = row.paneId
            forceActiveFocus()
        }

        Keys.onPressed: (event) => {
            if (event.key === Qt.Key_Down || event.key === Qt.Key_Up) {
                const i = automation.inboxModel.indexOf(list.selectedPane)
                const next = i < 0 ? 0 : i + (event.key === Qt.Key_Down ? 1 : -1)
                if (next >= 0 && next < list.count) list.select(next)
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
            }
        }

        delegate: Item {
            id: rowItem
            required property var row
            required property string paneId
            required property int index
            readonly property bool selected: list.selectedPane === paneId
            readonly property bool active: row.viewing
                                           || (!row.headless && win.currentGrid !== null
                                               && win.currentGrid.tabId === row.tabId)
            readonly property color tone: panel.bucketColor(row.bucketName)
            width: list.width
            height: column.y + column.implicitHeight + 8

            Rectangle {
                anchors.fill: parent
                visible: rowItem.selected || rowItem.active || rowHover.hovered
                color: rowItem.selected ? Qt.rgba(1, 1, 1, 0.07) : Qt.rgba(1, 1, 1, 0.035)
            }
            Rectangle {
                visible: rowItem.selected
                x: 2
                y: 6
                width: 2
                height: parent.height - 12
                radius: 1
                color: Qt.rgba(rowItem.tone.r, rowItem.tone.g, rowItem.tone.b, 0.8)
            }

            HoverHandler { id: rowHover; cursorShape: Qt.PointingHandCursor }
            TapHandler {
                acceptedButtons: Qt.LeftButton
                gesturePolicy: TapHandler.ReleaseWithinBounds
                onTapped: panel.openAgent(rowItem.row, false)
            }

            Text {
                id: dot
                x: 10
                y: 7
                text: "●"
                color: rowItem.tone
                font.pixelSize: Math.round(10 * config.sidebarTextScale)
            }

            Column {
                id: column
                anchors.left: dot.right
                anchors.leftMargin: 7
                anchors.right: parent.right
                anchors.rightMargin: 8
                y: 5
                spacing: 2

                // Task or role, with the time it has been running.
                Item {
                    width: parent.width
                    height: titleText.implicitHeight
                    Text {
                        id: titleText
                        width: parent.width - runningText.implicitWidth - pills.width - 10
                        text: rowItem.row.title
                        color: appTheme.foreground
                        font.pixelSize: Math.round(13 * config.sidebarTextScale)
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
                            model: [rowItem.row.headless ? qsTr("No pane") : "",
                                    rowItem.row.sandboxed ? qsTr("Sandboxed") : ""].filter(t => t.length > 0)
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
                    Text {
                        id: runningText
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: rowItem.row.running || ""
                        color: appTheme.overlay0
                        font.pixelSize: Math.round(10 * config.sidebarTextScale)
                        font.features: { "tnum": 1 }
                    }
                }
                // The live one-line status, then the task it works on.
                Text {
                    width: parent.width
                    text: rowItem.row.status + (rowItem.row.task ? "  ·  " + rowItem.row.task : "")
                    color: rowItem.tone
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    elide: Text.ElideRight
                }
                // Repo and branch, and what it has cost.
                Text {
                    readonly property string where: [rowItem.row.repo || "", rowItem.row.branch || ""]
                                                    .filter(t => t.length > 0).join(" ⎇ ")
                    visible: text.length > 0
                    width: parent.width
                    text: [where, rowItem.row.cost || ""].filter(t => t.length > 0).join("  ·  ")
                    color: appTheme.subtext0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    font.features: { "tnum": 1 }
                    elide: Text.ElideRight
                }
                // What it last said.
                Text {
                    visible: (rowItem.row.lastReply || "").length > 0
                    width: parent.width
                    text: "“" + (rowItem.row.lastReply || "") + "”"
                    color: appTheme.overlay0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    font.italic: true
                    elide: Text.ElideRight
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
