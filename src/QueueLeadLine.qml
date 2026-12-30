import QtQuick
import QtQuick.Controls
import "AgentColors.js" as AgentColors

// Who leads a stack or an item (docs/queue.md, "The lead"), from cortlandd's
// lead_pane: "Lead: ● Plan search work · idle", which goes to that pane when
// tapped, or why questions come to you, with New lead beside it (Change lead…
// from a cortlandd without it), and how far a new lead is. The
// state is the window's own (the Agents panel's row for that pane), so a
// lead's turns don't reload the queue. On a stack's track and in the drawer.
Item {
    id: lead

    // The QueueView, for its colors and scale, goToPane and Change lead….
    property var qv
    property var leadPane: null
    // What Change lead… changes: {id (an item or a stack), stack?, lead?}.
    property var target: ({})
    // "Lead: " in front: not where a label says it.
    property bool prefix: true
    property bool canChange: true
    // It may still have questions. Finished: only whether the lead is there.
    property bool asks: true
    property int size: 12

    readonly property bool led: !!leadPane && !!leadPane.open && !!leadPane.agent
    // The pane's row in the Agents panel; none for a pane of another window.
    readonly property var agents: typeof automation !== "undefined" && automation ? automation.inboxModel : null
    property var row: ({})
    function look() {
        const r = agents && leadPane ? agents.find(leadPane.pane) : ({})
        row = r.kept ? ({}) : r
    }
    onAgentsChanged: look()
    onLeadPaneChanged: look()
    Component.onCompleted: look()
    Connections {
        target: lead.agents
        function onDataChanged() { lead.look() }
        function onRowsInserted() { lead.look() }
        function onRowsRemoved() { lead.look() }
    }
    readonly property string stateText: row.stateWord || ""
    // A new lead that takes over: from the click here, then as cortlandd says.
    // While it needs you, its state says so instead.
    readonly property var asked: (leadPane && qv.newLeads[leadPane.pane]) || null
    readonly property var starting: !leadPane || (led && (row.bucketName === "asking" || row.bucketName === "approval")) ? null
        : leadPane.starting || (asked && !asked.error ? { step: "gathering" } : null)
    readonly property string startingText: {
        if (!starting) return ""
        if (starting.step !== "reading") return qsTr("New lead · gathering the discussion…")
        const items = starting.items === 1 ? qsTr("1 item") : qsTr("%1 items").arg(starting.items)
        return (starting.discussion ? qsTr("New lead · reading the discussion and %1") : qsTr("New lead · reading %1")).arg(items)
            + " · " + qv.elapsedText(Math.max(nowMs, Date.now()) - Date.parse(starting.since))
    }
    property real nowMs: Date.now()
    Timer {
        interval: 1000
        repeat: true
        running: lead.visible && !!lead.starting && lead.starting.step === "reading"
        onTriggered: lead.nowMs = Date.now()
    }
    readonly property string problem: !leadPane || led || starting ? ""
        : asks && asked && asked.error ? qsTr("Couldn't start a new lead: %1").arg(asked.error)
        : !asks ? (leadPane.open ? qsTr("No agent in the lead's pane") : qsTr("Lead closed"))
        : leadPane.open ? qsTr("No agent in the lead's pane · questions come to you")
                        : qsTr("Lead closed · questions come to you")

    visible: !!leadPane
    implicitHeight: !leadPane ? 0 : starting ? startingLine.height : led ? open.height : closed.height
    height: implicitHeight

    Item {
        id: open
        visible: lead.led && !lead.starting
        // As wide as what it says, so a tap beside it isn't one on it.
        width: Math.min(lead.width, Math.max(label.x + label.width, stateLabel.x + stateLabel.width))
        height: stacked ? stateLabel.y + stateLabel.height : label.height
        readonly property real room: lead.width - label.x
        // The state is never cut: where it would leave the label too little
        // room, it goes on a line of its own.
        readonly property bool stacked: lead.stateText.length > 0
            && room - beside.implicitWidth < Math.min(label.implicitWidth, lead.qv.px(48))
        // The state as it's written beside the label, to measure.
        Text { id: beside; visible: false; font: stateLabel.font; text: " · " + lead.stateText }
        Text {
            id: before
            text: lead.prefix ? qsTr("Lead:") + " " : ""
            color: label.color
            font.pixelSize: lead.qv.px(lead.size)
        }
        Rectangle {
            id: dot
            objectName: lead.objectName + ":dot"
            x: before.width
            y: (label.height - height) / 2
            width: lead.qv.px(8); height: width; radius: width / 2
            color: { appTheme.foreground; return AgentColors.bucket(appTheme, lead.row.bucketName || "") }
        }
        Text {
            id: label
            objectName: lead.objectName + ":label"
            x: dot.x + dot.width + lead.qv.px(5)
            width: Math.max(0, Math.min(implicitWidth, open.stacked ? open.room : open.room - stateLabel.implicitWidth))
            text: lead.leadPane ? lead.leadPane.label || "" : ""
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: hover.hovered ? lead.qv.cText : lead.qv.cSub
            font.pixelSize: lead.qv.px(lead.size)
            font.underline: hover.hovered
        }
        Text {
            id: stateLabel
            objectName: lead.objectName + ":state"
            x: open.stacked ? 0 : label.x + (label.truncated ? Math.min(label.width, Math.ceil(label.contentWidth)) : label.width)
            y: open.stacked ? label.height : 0
            width: open.stacked ? Math.min(implicitWidth, lead.width) : implicitWidth
            wrapMode: open.stacked ? Text.WordWrap : Text.NoWrap
            text: lead.stateText ? (open.stacked ? "" : " · ") + lead.stateText : ""
            color: label.color
            font.pixelSize: lead.qv.px(lead.size)
        }
        Accessible.role: Accessible.Button
        Accessible.name: qsTr("Lead: %1").arg(label.text) + (lead.stateText ? " · " + lead.stateText : "")
        Accessible.onPressAction: lead.go()
        HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
        TapHandler {  // as QueueView's Tap
            gesturePolicy: TapHandler.ReleaseWithinBounds
            onPressedChanged: lead.qv.press(pressed)
            onTapped: lead.go()
        }
        ToolTip.visible: hover.hovered
        ToolTip.delay: 600
        ToolTip.text: !lead.asks ? qsTr("Go to the lead")
                                 : lead.target.stack ? qsTr("Go to the lead: this stack's workers ask it first")
                                        : qsTr("Go to the lead: its worker asks it first")
    }
    function go() { if (led) qv.goToPane(leadPane.pane) }

    Item {
        id: startingLine
        readonly property bool opens: !!lead.starting && lead.starting.step === "reading"
        visible: !!lead.starting
        width: Math.min(lead.width, words.x + words.width)
        height: words.height
        Rectangle {
            id: pulse
            objectName: lead.objectName + ":pulse"
            y: (words.height / Math.max(1, words.lineCount) - height) / 2
            width: lead.qv.px(8); height: width; radius: width / 2
            color: lead.qv.cRunning
            SequentialAnimation on opacity {
                running: startingLine.visible
                loops: Animation.Infinite
                NumberAnimation { from: 1.0; to: 0.3; duration: 900; easing.type: Easing.InOutSine }
                NumberAnimation { from: 0.3; to: 1.0; duration: 900; easing.type: Easing.InOutSine }
            }
        }
        Text {
            id: words
            objectName: lead.objectName + ":starting"
            x: pulse.width + lead.qv.px(5)
            width: Math.min(implicitWidth, lead.width - x)
            text: lead.startingText
            wrapMode: Text.WordWrap
            color: startingLine.opens && startingHover.hovered ? lead.qv.cText : lead.qv.cSub
            font.pixelSize: lead.qv.px(lead.size)
            font.underline: startingLine.opens && startingHover.hovered
        }
        Accessible.role: startingLine.opens ? Accessible.Button : Accessible.StaticText
        Accessible.name: words.text
        Accessible.onPressAction: startingLine.go()
        function go() { if (opens) lead.qv.goToPane(lead.leadPane.pane) }
        HoverHandler { id: startingHover; cursorShape: startingLine.opens ? Qt.PointingHandCursor : Qt.ArrowCursor }
        TapHandler {
            enabled: startingLine.opens
            gesturePolicy: TapHandler.ReleaseWithinBounds
            onPressedChanged: lead.qv.press(pressed)
            onTapped: startingLine.go()
        }
    }

    Flow {
        id: closed
        visible: !!lead.leadPane && !lead.led && !lead.starting
        width: lead.width
        spacing: lead.qv.px(6)
        Text {
            objectName: lead.objectName + ":problem"
            width: Math.min(implicitWidth, lead.width)
            wrapMode: Text.WordWrap
            text: lead.problem
            color: lead.asks ? lead.qv.cBlocked : lead.qv.cSub
            font.pixelSize: lead.qv.px(lead.size)
        }
        QueueButton {
            id: change
            objectName: lead.objectName + ":change"
            qv: lead.qv
            shown: lead.canChange
            size: 24
            maxWidth: lead.width
            // An older cortlandd can't start one.
            readonly property bool starts: !!lead.leadPane && !!lead.leadPane.new_lead
            text: starts ? qsTr("New lead") : qsTr("Change lead\u2026")
            ToolTip.visible: starts && hovered
            ToolTip.delay: 600
            ToolTip.text: qsTr("Starts an agent that reads the original discussion and these items, then leads them")
            onClicked: starts ? lead.qv.newLead(lead.target.id, lead.leadPane.pane) : lead.qv.changeLead(lead.target, change)
        }
    }
}
