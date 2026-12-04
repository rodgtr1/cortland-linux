import QtQuick
import QtQuick.Controls

// The Agents panel, as in the Mac app: edits waiting for review on top, then
// one row per tab that has an agent (or a failed command you haven't seen),
// needing input first. Each row shows the tab, its state and how long it has
// been in it, model, cost and turns, and how full the context window is.
// Clicking a row switches to the tab. A session total sits at the bottom.
Rectangle {
    id: panel
    color: appTheme.mantle
    // A commit or rewind made while the panel was hidden changes the counts.
    onVisibleChanged: if (visible) turnTracker.recomputeStopped()

    signal activated(string paneId)

    function stateColor(state) {
        if (state === "ready") return appTheme.success
        if (state === "working") return appTheme.warning
        if (state === "done") return appTheme.accent
        if (state === "failed") return appTheme.error
        return appTheme.overlay0
    }

    // Green while there is room, then yellow, then red near the limit.
    function contextColor(fraction) {
        if (fraction < 0.6) return appTheme.success
        if (fraction < 0.85) return appTheme.warning
        return appTheme.error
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

    ListView {
        id: list
        anchors.top: elsewhere.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: footer.visible ? footer.top : parent.bottom
        clip: true
        spacing: 2
        model: automation.agentTabs
        boundsBehavior: Flickable.StopAtBounds

        delegate: Item {
            id: row
            required property var modelData
            readonly property bool active: win.currentGrid !== null && win.currentGrid.tabId === modelData.tabId
            readonly property color stateColor: panel.stateColor(modelData.state)
            readonly property var lines: modelData.telemetry || []
            width: list.width
            height: column.y + column.implicitHeight + 8

            Rectangle {
                anchors.fill: parent
                visible: row.active
                color: Qt.rgba(1, 1, 1, 0.04)
            }
            Rectangle {
                visible: row.active
                x: 2
                y: 6
                width: 2
                height: parent.height - 12
                radius: 1
                color: Qt.rgba(row.stateColor.r, row.stateColor.g, row.stateColor.b, 0.7)
            }

            TapHandler { onTapped: panel.activated(row.modelData.paneId) }

            Text {
                id: dot
                x: 10
                y: 7
                text: "●"
                color: row.stateColor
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

                Item {
                    width: parent.width
                    height: titleText.implicitHeight
                    Text {
                        id: titleText
                        width: parent.width - (sandboxPill.visible ? sandboxPill.width + 6 : 0)
                        // What the session is about, once it has a title;
                        // the tab's own name moves to the status line.
                        text: row.modelData.sessionTitle || row.modelData.title || qsTr("Terminal")
                        color: appTheme.foreground
                        font.pixelSize: Math.round(13 * config.sidebarTextScale)
                        font.weight: Font.Medium
                        elide: Text.ElideRight
                    }
                    // The tab has a sandboxed pane (sandbox.h).
                    Rectangle {
                        id: sandboxPill
                        visible: row.modelData.sandboxed === true
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        width: sandboxLabel.implicitWidth + 12
                        height: sandboxLabel.implicitHeight + 2
                        radius: height / 2
                        color: "transparent"
                        border.width: 1
                        border.color: Qt.rgba(appTheme.accent.r, appTheme.accent.g, appTheme.accent.b, 0.45)
                        Text {
                            id: sandboxLabel
                            anchors.centerIn: parent
                            text: qsTr("Sandboxed")
                            color: appTheme.accent
                            font.pixelSize: Math.round(9 * config.sidebarTextScale)
                            font.weight: Font.Medium
                        }
                    }
                }
                // Status first, so a long folder or branch name can't elide it.
                Item {
                    width: parent.width
                    height: detailText.implicitHeight
                    Text {
                        id: detailText
                        width: Math.min(implicitWidth, parent.width)
                        text: row.modelData.detail
                        color: row.stateColor
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        elide: Text.ElideRight
                    }
                    Text {
                        visible: !!row.modelData.sessionTitle && !!row.modelData.title
                        anchors.left: detailText.right
                        anchors.right: parent.right
                        text: "  \u00b7  " + (row.modelData.title || "")
                        color: appTheme.subtext0
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        elide: Text.ElideRight
                    }
                }
                // The tab's task and its workers; a worker opens its pane.
                Text {
                    visible: row.modelData.task !== undefined
                    width: parent.width
                    topPadding: 2
                    text: row.modelData.task || ""
                    color: appTheme.foreground
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    font.weight: Font.Medium
                    elide: Text.ElideRight
                }
                Repeater {
                    model: row.modelData.workers || []
                    delegate: Item {
                        id: workerRow
                        required property var modelData
                        width: column.width
                        height: workerText.implicitHeight + 2
                        readonly property color tone: {
                            const t = modelData.tone
                            if (t === "attention" || t === "bad") return appTheme.error
                            if (t === "active") return appTheme.warning
                            if (t === "waiting") return appTheme.palette(4)
                            if (t === "good") return appTheme.success
                            return appTheme.overlay0
                        }
                        Text {
                            id: workerDot
                            x: 2
                            anchors.verticalCenter: parent.verticalCenter
                            text: "●"
                            color: workerRow.tone
                            font.pixelSize: Math.round(7 * config.sidebarTextScale)
                        }
                        Text {
                            id: workerText
                            anchors.left: workerDot.right
                            anchors.leftMargin: 5
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: workerRow.modelData.label + "  \u00b7  " + workerRow.modelData.status
                            color: workerHover.hovered ? appTheme.foreground : appTheme.subtext0
                            font.pixelSize: Math.round(11 * config.sidebarTextScale)
                            elide: Text.ElideRight
                        }
                        HoverHandler { id: workerHover; cursorShape: Qt.PointingHandCursor }
                        // Takes the tap for itself, so the row's own handler
                        // (which opens the lead) doesn't fire too.
                        TapHandler {
                            gesturePolicy: TapHandler.ReleaseWithinBounds
                            onTapped: panel.activated(workerRow.modelData.paneId)
                        }
                    }
                }
                Repeater {
                    model: row.lines
                    delegate: Text {
                        id: line
                        required property var modelData
                        width: column.width
                        text: modelData.text
                        color: appTheme.overlay0
                        font.pointSize: 8
                        font.features: { "tnum": 1 }
                        elide: Text.ElideRight
                        HoverHandler { id: lineHover }
                        ToolTip.visible: lineHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: modelData.tooltip
                    }
                }
                // "N files changed" by the tab's agents this turn: opens the turn.
                Text {
                    id: filesLine
                    readonly property var files: (turnTracker.changedFilesTick, turnTracker.rowFiles(row.modelData.paneIds || []))
                    visible: files.count > 0
                    width: parent.width
                    text: files.count === 1 ? qsTr("1 file changed") : qsTr("%1 files changed").arg(files.count)
                    color: filesHover.hovered ? appTheme.accent : appTheme.overlay0
                    font.pointSize: 8
                    font.features: { "tnum": 1 }
                    elide: Text.ElideRight
                    HoverHandler { id: filesHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler {
                        onTapped: win.openChanges(filesLine.files.repositoryRoot, { followedPane: filesLine.files.paneId })
                    }
                }
                // How full the context window is.
                Item {
                    visible: row.modelData.contextFraction !== undefined
                    width: parent.width - 2
                    height: 9
                    Rectangle {
                        y: 5
                        width: parent.width
                        height: 4
                        radius: 2
                        color: Qt.rgba(appTheme.surface1.r, appTheme.surface1.g, appTheme.surface1.b, 0.6)
                        Rectangle {
                            width: parent.width * Math.max(0.02, row.modelData.contextFraction || 0)
                            height: parent.height
                            radius: 2
                            color: panel.contextColor(row.modelData.contextFraction || 0)
                        }
                    }
                    HoverHandler { id: barHover }
                    ToolTip.visible: barHover.hovered
                    ToolTip.delay: 600
                    ToolTip.text: row.modelData.contextTooltip || ""
                }
            }
        }

        Text {
            visible: list.count === 0 && approvals.count === 0 && elsewhere.sessions.length === 0
            anchors.horizontalCenter: parent.horizontalCenter
            y: 40
            width: parent.width - 24
            horizontalAlignment: Text.AlignHCenter
            text: qsTr("No agent activity.\nAgent states from Claude/Codex\nsessions appear here.")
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
