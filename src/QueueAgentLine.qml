import QtQuick

// What a fix's agent is doing (docs/queue.md, "Fix with an agent"), under what
// it's fixing: on its card, in its drawer and in All. The words are
// queuenext.h's fixAgentLine; the time is counted here, from its `since`.
Row {
    id: row
    property var qv
    property var line: null
    property int size: 12
    property real nowMs: Date.now()
    readonly property real ms: line && line.since ? Math.max(nowMs, Date.now()) - Date.parse(line.since) : 0
    readonly property string text: !line ? "" : line.text + (ms < 60000 ? "" : " · " + qv.stepTime(ms))
    visible: !!line
    spacing: qv.px(6)

    Timer {
        interval: 10000
        repeat: true
        running: row.visible && !!(row.line || {}).since
        onTriggered: row.nowMs = Date.now()
    }
    Rectangle {
        id: dot
        visible: !!row.line && row.line.tone === "run"
        y: (words.implicitHeight / Math.max(1, words.lineCount) - height) / 2
        width: row.qv.px(7)
        height: width
        radius: width / 2
        color: row.qv.cRunning
        SequentialAnimation on opacity {
            running: dot.visible
            loops: Animation.Infinite
            NumberAnimation { from: 1.0; to: 0.3; duration: 900; easing.type: Easing.InOutSine }
            NumberAnimation { from: 0.3; to: 1.0; duration: 900; easing.type: Easing.InOutSine }
        }
    }
    Text {
        id: words
        width: row.width - (dot.visible ? dot.width + row.spacing : 0)
        text: row.text
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: row.line ? row.qv.toneOf(row.line.tone) : row.qv.cSub
        font.pixelSize: row.qv.px(row.size)
        font.weight: Font.Medium
    }
}
