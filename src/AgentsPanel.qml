import QtQuick
import QtQuick.Controls

// The Agents panel: every pane an agent has run in, with its state, model,
// how full its context window is, and what it has cost so far. Clicking a row
// jumps to the pane.
Rectangle {
    id: panel
    color: appTheme.surface

    signal activated(string paneId)
    property bool showHeading: true

    function stateLabel(state) {
        if (state === "working") return qsTr("Working")
        if (state === "ready") return qsTr("Needs input")
        if (state === "done") return qsTr("Done")
        return qsTr("Idle")
    }

    function stateColor(state) {
        if (state === "working") return appTheme.accent
        if (state === "ready") return appTheme.palette(3)
        if (state === "done") return appTheme.palette(2)
        return appTheme.muted
    }

    // Green while there is plenty of room, then yellow, then red as the
    // session nears its context limit.
    function contextColor(fraction) {
        if (fraction >= 0.85) return appTheme.palette(1)
        if (fraction >= 0.6) return appTheme.palette(3)
        return appTheme.palette(2)
    }

    function elapsed(seconds) {
        if (seconds < 60) return qsTr("%1s").arg(seconds)
        if (seconds < 3600) return qsTr("%1m").arg(Math.floor(seconds / 60))
        return qsTr("%1h").arg(Math.floor(seconds / 3600))
    }

    function tokens(n) {
        if (n >= 1000000) return (n / 1000000).toLocaleString(Qt.locale(), 'f', 1) + "M"
        if (n >= 1000) return Math.round(n / 1000) + "k"
        return String(n)
    }

    Text {
        id: heading
        visible: panel.showHeading
        height: visible ? implicitHeight : 0
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.margins: panel.showHeading ? 14 : 0
        text: qsTr("Agents")
        color: appTheme.foreground
        font.pixelSize: 13
        font.weight: Font.DemiBold
    }

    // Edits waiting for review, oldest first.
    Column {
        id: review
        anchors.top: heading.bottom
        anchors.topMargin: approvals.count > 0 ? 10 : 0
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 10
        anchors.rightMargin: 10
        spacing: 8
        Text {
            visible: approvals.count > 0
            text: qsTr("%n edit(s) to review", "", approvals.count)
            color: appTheme.palette(3)
            font.pixelSize: 11
            font.weight: Font.Medium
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

    ListView {
        id: list
        anchors.top: review.bottom
        anchors.topMargin: 10
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        clip: true
        spacing: 2
        model: automation.agentRows
        boundsBehavior: Flickable.StopAtBounds

        delegate: Rectangle {
            id: row
            required property var modelData
            readonly property bool current: modelData.paneId === automation.currentPaneId
            width: list.width
            height: column.implicitHeight + 16
            color: current ? appTheme.background : hover.hovered ? Qt.lighter(appTheme.surface, 1.12) : "transparent"

            HoverHandler { id: hover }
            TapHandler { onTapped: panel.activated(row.modelData.paneId) }

            Rectangle {
                id: dot
                x: 14
                y: 14
                width: 8
                height: 8
                radius: 4
                color: panel.stateColor(row.modelData.state)
                SequentialAnimation on opacity {
                    running: row.modelData.state === "working"
                    loops: Animation.Infinite
                    alwaysRunToEnd: true
                    NumberAnimation { from: 1; to: 0.35; duration: 700; easing.type: Easing.InOutSine }
                    NumberAnimation { from: 0.35; to: 1; duration: 700; easing.type: Easing.InOutSine }
                }
            }

            Column {
                id: column
                anchors.left: dot.right
                anchors.leftMargin: 10
                anchors.right: parent.right
                anchors.rightMargin: 14
                y: 8
                spacing: 4

                Row {
                    width: parent.width
                    spacing: 6
                    Text {
                        width: parent.width - stateText.width - 6
                        text: row.modelData.tab || row.modelData.directory || qsTr("Shell")
                        color: appTheme.foreground
                        font.pixelSize: 12
                        elide: Text.ElideRight
                    }
                    Text {
                        id: stateText
                        text: panel.stateLabel(row.modelData.state) + " · " + panel.elapsed(row.modelData.sinceSeconds)
                        color: panel.stateColor(row.modelData.state)
                        font.pixelSize: 11
                    }
                }

                Text {
                    visible: text.length > 0
                    width: parent.width
                    text: {
                        const parts = []
                        if (row.modelData.model) parts.push(row.modelData.model)
                        if (row.modelData.costUsd !== undefined)
                            parts.push("$" + row.modelData.costUsd.toLocaleString(Qt.locale(), 'f', 2))
                        if (row.modelData.turns) parts.push(qsTr("%n turn(s)", "", row.modelData.turns))
                        return parts.join(" · ")
                    }
                    color: appTheme.foreground
                    opacity: 0.6
                    font.pixelSize: 11
                    elide: Text.ElideRight
                }

                // How full the context window is.
                Item {
                    visible: row.modelData.contextFraction !== undefined
                    width: parent.width
                    height: 14
                    Rectangle {
                        anchors.left: parent.left
                        anchors.right: percent.left
                        anchors.rightMargin: 8
                        anchors.verticalCenter: parent.verticalCenter
                        height: 4
                        radius: 2
                        color: appTheme.muted
                        Rectangle {
                            width: parent.width * (row.modelData.contextFraction || 0)
                            height: parent.height
                            radius: 2
                            color: panel.contextColor(row.modelData.contextFraction || 0)
                            Behavior on width { NumberAnimation { duration: 250 } }
                        }
                    }
                    Text {
                        id: percent
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: row.modelData.contextFraction !== undefined
                              ? qsTr("%1% of %2").arg(Math.round(row.modelData.contextFraction * 100))
                                                 .arg(panel.tokens(row.modelData.contextWindow))
                              : ""
                        color: appTheme.foreground
                        opacity: 0.6
                        font.pixelSize: 10
                    }
                }
            }
        }

        Text {
            visible: list.count === 0
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: 14
            text: qsTr("No agents yet. Start claude, codex, or pi in a pane and it shows up here.")
            color: appTheme.foreground
            opacity: 0.55
            font.pixelSize: 12
            wrapMode: Text.WordWrap
        }
    }
}
