import QtQuick
import QtQuick.Controls

// One check's result as a status pill (verify.h): a rounded, softly tinted
// chip with a glyph, the name and how long it took, so a row of them reads as
// results rather than as choices. Green passed, red failed or timed out, amber
// running (its dot pulses), neutral waiting or stopped. Used by the changes
// pane's Checks row and the Changes panel's Checks section.
Rectangle {
    id: pill

    // The check, as VerifyModel::stateFor gives it: name, state, durationMs...
    property var check: ({})
    // What to show instead of the check's own name and time (the collapsed
    // "All 2 checks passed" pill); the state still picks the colour and glyph.
    property string label: ""
    // "▼" or "▲" after the text, for a pill that opens something.
    property string chevron: ""
    // Its output is showing below.
    property bool open: false
    // Clickable: a pointing cursor and a hover tint.
    property bool interactive: true
    property int fontSize: 11
    property string tip: ""
    signal clicked()

    readonly property string checkState: check.state || "stopped"
    readonly property color tone: pill.toneOf(checkState)
    // The text on the tint: the tone itself on a dark theme, a deeper shade
    // of it on a light one, where yellow and green on their own tint wash out.
    readonly property color ink: appTheme.dark ? tone : Qt.darker(tone, 1.45)

    function toneOf(s) {
        switch (s) {
        case "passed": return appTheme.success
        case "failed": case "timedOut": return appTheme.error
        case "running": case "waitTimedOut": return appTheme.warning
        default: return appTheme.overlay0
        }
    }
    function glyph(s) {
        switch (s) {
        case "passed": return "✓"
        case "failed": case "timedOut": return "✗"
        case "waitTimedOut": return "!"
        case "running": return "●"
        case "queued": return "○"
        default: return "–"
        }
    }
    function duration(c) {
        if (c.state === "timedOut") return qsTr("timed out")
        // Behind another build: the wait isn't the command's run time.
        if (c.state === "waitTimedOut") return qsTr("lock busy")
        if (c.state === "running" && c.waiting) return qsTr("waiting for %1").arg(c.lockName || qsTr("a lock"))
        if (c.state !== "passed" && c.state !== "failed") return ""
        const ms = c.durationMs || 0
        return ms < 10000 ? qsTr("%1s").arg((ms / 1000).toFixed(1))
             : ms < 60000 ? qsTr("%1s").arg(Math.round(ms / 1000))
             : qsTr("%1m %2s").arg(Math.floor(ms / 60000)).arg(Math.round(ms / 1000) % 60)
    }

    readonly property bool tinted: checkState === "passed" || checkState === "failed" || checkState === "timedOut" || checkState === "waitTimedOut" || checkState === "running"
    readonly property real tintAlpha: open ? 0.34 : interactive && hover.hovered ? 0.28 : 0.18

    implicitWidth: content.implicitWidth + Math.round(fontSize * 1.6)
    implicitHeight: Math.round(fontSize * 1.9)
    radius: height / 2
    color: tinted ? Qt.alpha(tone, tintAlpha)
                  : (open || (interactive && hover.hovered)) ? appTheme.surface1 : appTheme.surface0
    border.width: open ? 1 : 0
    border.color: Qt.alpha(tone, 0.7)

    Row {
        id: content
        anchors.centerIn: parent
        spacing: Math.round(pill.fontSize * 0.4)
        Text {
            id: glyphText
            anchors.verticalCenter: parent.verticalCenter
            text: pill.glyph(pill.checkState)
            color: pill.ink
            font.pixelSize: pill.checkState === "running" ? pill.fontSize - 2 : pill.fontSize
            font.weight: Font.Bold
            SequentialAnimation on opacity {
                running: pill.checkState === "running" && pill.visible
                loops: Animation.Infinite
                onRunningChanged: if (!running) glyphText.opacity = 1
                NumberAnimation { to: 0.25; duration: 600; easing.type: Easing.InOutQuad }
                NumberAnimation { to: 1; duration: 600; easing.type: Easing.InOutQuad }
            }
        }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            text: pill.label.length > 0 ? pill.label : (pill.check.name || "")
            color: pill.tinted ? pill.ink : appTheme.subtext0
            font.pixelSize: pill.fontSize
            font.weight: Font.Medium
            textFormat: Text.PlainText
        }
        Text {
            readonly property string d: pill.label.length > 0 ? "" : pill.duration(pill.check)
            visible: d.length > 0
            anchors.verticalCenter: parent.verticalCenter
            text: d
            color: pill.tinted ? Qt.alpha(pill.ink, 0.8) : appTheme.overlay0
            font.pixelSize: pill.fontSize - 1
            font.features: { "tnum": 1 }
        }
        Text {
            visible: pill.chevron.length > 0
            anchors.verticalCenter: parent.verticalCenter
            text: pill.chevron
            color: pill.tinted ? pill.ink : appTheme.overlay0
            font.pixelSize: Math.round(pill.fontSize * 0.75)
        }
    }

    HoverHandler { id: hover; cursorShape: pill.interactive ? Qt.PointingHandCursor : Qt.ArrowCursor }
    TapHandler { enabled: pill.interactive; onTapped: pill.clicked() }
    ToolTip.visible: hover.hovered && tip.length > 0
    ToolTip.delay: 400
    ToolTip.text: tip
}
