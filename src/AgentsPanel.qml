import QtQuick
import QtQuick.Controls

// The Agents panel: edits waiting for review on top, then the inbox, one row
// per agent session (in a pane, or headless in cortlandd), sorted by what
// needs you: asking, approval waiting, failed, done, working. Each row shows
// its task or role, repo and branch, a live one-line status, what it last
// said, cost and time running. The selected row shows its latest output.
// Keys on the selected row: Enter opens it in a pane, Space peeks at its
// output, R replies without opening it. A session total sits at the bottom.
Rectangle {
    id: panel
    color: appTheme.mantle
    // A commit or rewind made while the panel was hidden changes the counts.
    onVisibleChanged: if (visible) turnTracker.recomputeStopped()

    signal activated(string paneId)

    // The selected agent's latest output, and how many lines of it show.
    property string previewText: ""
    readonly property int previewLines: 6
    // The selected row's reply field is open.
    property bool replying: false

    function bucketColor(bucket) {
        if (bucket === "asking") return appTheme.success
        if (bucket === "approval") return appTheme.palette(4)
        if (bucket === "failed") return appTheme.error
        if (bucket === "done") return appTheme.accent
        if (bucket === "working") return appTheme.warning
        return appTheme.overlay0
    }

    // A row with a pane goes to it; a headless one opens in a tab of its own.
    function openAgent(row) {
        if (!row) return
        replying = false
        if (row.headless) win.openHeadlessSession(row.paneId)
        else activated(row.paneId)
    }
    function peek(row) {
        if (!row) return
        replying = false
        peekPopup.agent = row
        peekPopup.text = ""
        peekPopup.open()
        automation.readAgentOutput(row.paneId, 60)
    }
    function startReply(row) {
        if (!row) return
        list.selectedPane = row.paneId
        replying = true
    }
    // Keys go to the inbox, with the agent that most needs you selected.
    function focusInbox() {
        if (list.selectedPane.length === 0 && list.count > 0) list.select(0)
        list.forceActiveFocus()
    }
    function refreshPreview() {
        if (list.selectedPane.length > 0) automation.readAgentOutput(list.selectedPane, previewLines)
        if (peekPopup.opened && peekPopup.agent) automation.readAgentOutput(peekPopup.agent.paneId, 60)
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

    // The inbox. Up/Down select, Enter opens, Space peeks, R replies.
    ListView {
        id: list
        anchors.top: elsewhere.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: footer.visible ? footer.top : parent.bottom
        clip: true
        spacing: 2
        model: automation.agentInbox
        boundsBehavior: Flickable.StopAtBounds
        // Selection is by pane id (selectedPane), so it follows its agent
        // when the inbox re-sorts; currentIndex only tracks it for scrolling.
        keyNavigationEnabled: false
        activeFocusOnTab: true
        highlightFollowsCurrentItem: false
        currentIndex: -1
        property string selectedPane: ""
        readonly property var selectedRow: {
            const rows = automation.agentInbox
            for (let i = 0; i < rows.length; ++i)
                if (rows[i].paneId === selectedPane) return rows[i]
            return null
        }
        onSelectedPaneChanged: {
            panel.replying = false
            panel.previewText = ""
            panel.refreshPreview()
            syncIndex()
        }
        onCountChanged: Qt.callLater(syncIndex)
        Connections {
            target: automation
            function onAgentRowsChanged() { Qt.callLater(list.syncIndex) }
        }
        function indexOfSelected() {
            const rows = automation.agentInbox
            for (let i = 0; i < rows.length; ++i)
                if (rows[i].paneId === selectedPane) return i
            return -1
        }
        function syncIndex() {
            const i = indexOfSelected()
            if (i < 0 && selectedPane.length > 0) selectedPane = ""
            if (currentIndex !== i) currentIndex = i
            if (i >= 0) positionViewAtIndex(i, ListView.Contain)
        }
        function select(index) {
            const rows = automation.agentInbox
            if (index >= 0 && index < rows.length) selectedPane = rows[index].paneId
            forceActiveFocus()
        }

        Keys.onPressed: (event) => {
            if (event.key === Qt.Key_Down || event.key === Qt.Key_Up) {
                const i = list.indexOfSelected()
                const next = i < 0 ? 0 : i + (event.key === Qt.Key_Down ? 1 : -1)
                if (next >= 0 && next < list.count) list.select(next)
                event.accepted = true
                return
            }
            const row = list.selectedRow
            if (!row) return
            if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                panel.openAgent(row)
                event.accepted = true
            } else if (event.key === Qt.Key_Space) {
                panel.peek(row)
                event.accepted = true
            } else if (event.key === Qt.Key_R && !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier))) {
                panel.startReply(row)
                event.accepted = true
            } else if (event.key === Qt.Key_Escape) {
                list.selectedPane = ""
                event.accepted = true
            }
        }

        delegate: Item {
            id: row
            required property var modelData
            required property int index
            readonly property bool selected: list.selectedPane === modelData.paneId
            readonly property bool active: !modelData.headless && win.currentGrid !== null
                                           && win.currentGrid.tabId === modelData.tabId
            readonly property color tone: panel.bucketColor(modelData.bucketName)
            width: list.width
            height: column.y + column.implicitHeight + 8

            Rectangle {
                anchors.fill: parent
                visible: row.selected || row.active || rowHover.hovered
                color: row.selected ? Qt.rgba(1, 1, 1, 0.07) : Qt.rgba(1, 1, 1, 0.035)
            }
            Rectangle {
                visible: row.selected
                x: 2
                y: 6
                width: 2
                height: parent.height - 12
                radius: 1
                color: Qt.rgba(row.tone.r, row.tone.g, row.tone.b, 0.8)
            }

            HoverHandler { id: rowHover }
            TapHandler {
                acceptedButtons: Qt.LeftButton
                onTapped: list.select(row.index)
                onDoubleTapped: panel.openAgent(row.modelData)
            }

            Text {
                id: dot
                x: 10
                y: 7
                text: "●"
                color: row.tone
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
                        text: row.modelData.title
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
                            model: [row.modelData.headless ? qsTr("No pane") : "",
                                    row.modelData.sandboxed ? qsTr("Sandboxed") : ""].filter(t => t.length > 0)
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
                        text: row.modelData.running || ""
                        color: appTheme.overlay0
                        font.pixelSize: Math.round(10 * config.sidebarTextScale)
                        font.features: { "tnum": 1 }
                    }
                }
                // The live one-line status, then the task it works on.
                Text {
                    width: parent.width
                    text: row.modelData.status + (row.modelData.task ? "  ·  " + row.modelData.task : "")
                    color: row.tone
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    elide: Text.ElideRight
                }
                // Repo and branch, and what it has cost.
                Text {
                    readonly property string where: [row.modelData.repo || "", row.modelData.branch || ""]
                                                    .filter(t => t.length > 0).join(" ⎇ ")
                    visible: text.length > 0
                    width: parent.width
                    text: [where, row.modelData.cost || ""].filter(t => t.length > 0).join("  ·  ")
                    color: appTheme.subtext0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    font.features: { "tnum": 1 }
                    elide: Text.ElideRight
                }
                // What it last said.
                Text {
                    visible: (row.modelData.lastReply || "").length > 0
                    width: parent.width
                    text: "“" + (row.modelData.lastReply || "") + "”"
                    color: appTheme.overlay0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    font.italic: true
                    elide: Text.ElideRight
                }

                // Selected: its latest output, the actions, and the reply field.
                Text {
                    id: previewLabel
                    visible: row.selected
                    width: parent.width
                    padding: 5
                    text: panel.previewText.length > 0 ? panel.previewText : qsTr("No output yet")
                    color: panel.previewText.length > 0 ? appTheme.subtext0 : appTheme.overlay0
                    font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                    font.pixelSize: Math.round(10 * config.sidebarTextScale)
                    elide: Text.ElideRight
                    wrapMode: Text.NoWrap
                    maximumLineCount: panel.previewLines
                    textFormat: Text.PlainText
                    Rectangle {
                        anchors.fill: parent
                        z: -1
                        radius: Math.min(4, appTheme.radius)
                        color: Qt.rgba(appTheme.crust.r, appTheme.crust.g, appTheme.crust.b, 0.7)
                    }
                }
                Row {
                    visible: row.selected && !panel.replying
                    spacing: 12
                    topPadding: 2
                    Repeater {
                        model: [{ label: qsTr("Open ↵"), act: "open" },
                                { label: qsTr("Peek ␣"), act: "peek" },
                                { label: qsTr("Reply R"), act: "reply" }]
                        delegate: Text {
                            id: action
                            required property var modelData
                            text: modelData.label
                            color: actionHover.hovered ? appTheme.accent : appTheme.overlay0
                            font.pixelSize: Math.round(11 * config.sidebarTextScale)
                            HoverHandler { id: actionHover; cursorShape: Qt.PointingHandCursor }
                            TapHandler {
                                gesturePolicy: TapHandler.ReleaseWithinBounds
                                onTapped: {
                                    if (action.modelData.act === "open") panel.openAgent(row.modelData)
                                    else if (action.modelData.act === "peek") panel.peek(row.modelData)
                                    else panel.startReply(row.modelData)
                                }
                            }
                        }
                    }
                }
                TextField {
                    id: replyField
                    visible: row.selected && panel.replying
                    width: parent.width
                    font.pixelSize: Math.round(12 * config.sidebarTextScale)
                    placeholderText: qsTr("Reply (Enter sends, Esc cancels)")
                    onVisibleChanged: if (visible) { text = ""; forceActiveFocus() }
                    Keys.onPressed: (event) => {
                        if (event.key === Qt.Key_Escape) {
                            panel.replying = false
                            list.forceActiveFocus()
                            event.accepted = true
                        } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                            if (text.trim().length > 0 && automation.replyToAgent(row.modelData.paneId, text)) {
                                panel.replying = false
                                list.forceActiveFocus()
                            }
                            event.accepted = true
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

    // Peek: a larger, live view of the agent's recent output.
    Popup {
        id: peekPopup
        property var agent: null
        property string text: ""
        parent: Overlay.overlay
        x: Math.round((parent.width - width) / 2)
        y: Math.round((parent.height - height) / 2)
        width: Math.min(parent.width - 80, 900)
        height: Math.min(parent.height - 80, 600)
        padding: 12
        modal: true
        focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        background: Rectangle {
            color: appTheme.mantle
            border.color: appTheme.surface1
            radius: Math.min(6, appTheme.radius)
        }
        onClosed: list.forceActiveFocus()
        contentItem: Item {
            focus: true
            Keys.onPressed: (event) => {
                if (!peekPopup.agent) return
                if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                    const a = peekPopup.agent
                    peekPopup.close()
                    panel.openAgent(a)
                    event.accepted = true
                } else if (event.key === Qt.Key_R || event.key === Qt.Key_Space) {
                    const a = peekPopup.agent
                    peekPopup.close()
                    if (event.key === Qt.Key_R) panel.startReply(a)
                    event.accepted = true
                }
            }
            Text {
                id: peekTitle
                width: parent.width
                text: peekPopup.agent ? peekPopup.agent.title + "  ·  " + peekPopup.agent.status : ""
                color: appTheme.foreground
                font.pixelSize: 13
                font.weight: Font.Medium
                elide: Text.ElideRight
            }
            Text {
                id: peekHint
                anchors.bottom: parent.bottom
                width: parent.width
                text: qsTr("Enter opens it in a pane · R replies · Esc closes")
                color: appTheme.overlay0
                font.pixelSize: 11
            }
            Flickable {
                id: peekFlick
                anchors.top: peekTitle.bottom
                anchors.topMargin: 8
                anchors.bottom: peekHint.top
                anchors.bottomMargin: 8
                width: parent.width
                clip: true
                contentHeight: peekText.implicitHeight
                onContentHeightChanged: contentY = Math.max(0, contentHeight - height)
                Text {
                    id: peekText
                    width: peekFlick.width
                    text: peekPopup.text.length > 0 ? peekPopup.text : qsTr("No output yet")
                    color: appTheme.subtext0
                    font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                    font.pixelSize: 12
                    textFormat: Text.PlainText
                    wrapMode: Text.NoWrap
                }
            }
        }
    }

    // Keeps the preview and the peek live.
    Timer {
        interval: 1500
        repeat: true
        running: panel.visible && (list.selectedPane.length > 0 || peekPopup.opened)
        onTriggered: panel.refreshPreview()
    }
    Connections {
        target: automation
        function onAgentOutput(paneId, text) {
            if (paneId === list.selectedPane) panel.previewText = text
            if (peekPopup.opened && peekPopup.agent && paneId === peekPopup.agent.paneId) peekPopup.text = text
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
