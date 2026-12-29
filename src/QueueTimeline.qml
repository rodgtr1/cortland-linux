import QtQuick

// An item's steps in order, each with how long it took (docs/queue.md, "The
// timeline"), from queue_show's `timeline`: what's done, sent back or waited
// for, what goes on now, and what comes next. A step with more to say (the
// whole feedback, a report, each check) opens on a click, as a line of
// earlier rounds does.
Column {
    id: view
    property var qv
    property var timeline: null
    property var item: ({})
    property var directories: []
    // What's open, by a step's key.
    property var opened: ({})
    signal openFile(string path)
    signal unresolved(string link)

    readonly property var steps: (timeline && timeline.steps) || []
    // The steps shown, those in an open fold after its line.
    readonly property var rows: {
        const out = []
        for (const s of steps) {
            out.push({ step: s, depth: 0 })
            if (s.state === "fold" && opened[s.key]) for (const in_ of s.steps || []) out.push({ step: in_, depth: 1 })
        }
        return out
    }
    // Moves with the list, which refreshes while something runs.
    readonly property real nowMs: { qv.vd; timeline; return Date.now() }

    function toggle(key) {
        const o = Object.assign({}, opened)
        o[key] = !o[key]
        opened = o
    }
    function hasMore(s) { return s.state === "fold" || !!s.body || (s.checks || []).length > 0 }
    // How long: "" when that wasn't recorded.
    function timeOf(s) {
        if (s.state === "now") return s.since ? qv.stepTime(nowMs - Date.parse(s.since) - (s.less_ms || 0)) : ""
        return s.ms === undefined ? "" : qv.stepTime(s.ms)
    }
    // How far the checks that run are: "3 of 5 passed · 1 failed"; "" when
    // that isn't known.
    readonly property string progress: {
        const p = timeline && timeline.now && timeline.now.progress
        if (!p) return ""
        const passed = qsTr("%1 of %2 passed").arg(p.passed).arg(p.total)
        return p.failed > 0 ? passed + " · " + qsTr("%1 failed").arg(p.failed) : passed
    }
    // On its own under the queue's run of them.
    function progressOf(s) { return s.state === "now" && !s.worker ? progress : "" }
    // What its worker is doing on the step going on now: "Running tests · 6m",
    // or its own checks: "Running the checks · 3 of 5 passed · 4m". As cortlandd last said it live, else as the detail has it; "" when its
    // agent doesn't say. The minutes are left out before the first.
    function doingOf(s) {
        if (s.state !== "now" || !s.worker || item.state !== "running") return ""
        const live = (qv.model.doing || {})[item.id]
        const doing = live === undefined ? s.doing : live
        if (!doing || !doing.text) return ""
        // Only beside the checks it's of: either may be newer than the other.
        const far = progress && doing.text === timeline.now.text ? " · " + progress : ""
        const ms = doing.since ? Math.max(nowMs, Date.now()) - Date.parse(doing.since) : 0
        return doing.text + far + (ms < 60000 ? "" : " · " + qv.stepTime(ms))
    }
    // Under a finished turn: "22m of it running tests".
    function testsOf(s) { return s.tests_ms ? qsTr("%1 of it running tests").arg(qv.stepTime(s.tests_ms)) : "" }
    function glyph(s) {
        return s.state === "done" ? "✓" : s.state === "failed" ? "✕" : s.state === "now" ? "●"
             : s.state === "next" ? "○" : s.state === "fold" ? (opened[s.key] ? "⌄" : "›") : "–"
    }
    function tone(s) {
        return s.state === "done" ? qv.cDone : s.state === "failed" ? qv.cDanger : s.state === "now" ? qv.tone(item.role) : qv.cSub
    }

    width: parent ? parent.width : 0
    spacing: qv.px(8)

    Repeater {
        model: view.rows
        delegate: Item {
            id: row
            required property var modelData
            required property int index
            readonly property var s: modelData.step
            readonly property bool more: view.hasMore(s)
            readonly property bool isOpen: !!view.opened[s.key]
            objectName: "queueStep:" + index
            x: modelData.depth * view.qv.px(16)
            width: view.width - x
            height: col.implicitHeight
            Text {
                id: mark
                width: view.qv.px(16)
                horizontalAlignment: Text.AlignHCenter
                text: view.glyph(row.s)
                color: view.tone(row.s)
                font.pixelSize: view.qv.px(13)
            }
            Column {
                id: col
                x: view.qv.px(24)
                width: parent.width - x
                spacing: view.qv.px(3)
                Item {
                    width: parent.width
                    height: Math.max(words.implicitHeight, time.implicitHeight)
                    Accessible.role: row.more ? Accessible.Button : Accessible.StaticText
                    Accessible.name: words.text + (time.text ? ", " + time.text : "")
                    Accessible.onPressAction: if (row.more) view.toggle(row.s.key)
                    Text {
                        id: words
                        objectName: "queueStepText:" + row.index
                        width: parent.width - time.width - view.qv.px(10)
                        text: row.s.text || ""
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        color: row.s.state === "next" || row.s.state === "fold" || row.s.state === "wait" ? view.qv.cSub : view.qv.cText
                        font.pixelSize: view.qv.px(13)
                        font.weight: row.s.state === "now" ? Font.DemiBold : Font.Normal
                        font.underline: row.more && hover.hovered
                    }
                    Text {
                        id: time
                        objectName: "queueStepTime:" + row.index
                        anchors.right: parent.right
                        text: view.timeOf(row.s)
                        color: view.qv.cSub
                        font.pixelSize: view.qv.px(12)
                    }
                    HoverHandler { id: hover; enabled: row.more; cursorShape: Qt.PointingHandCursor }
                    TapHandler {
                        enabled: row.more
                        gesturePolicy: TapHandler.ReleaseWithinBounds
                        onPressedChanged: view.qv.press(pressed)
                        onTapped: view.toggle(row.s.key)
                    }
                }
                Text {
                    objectName: "queueStepDoing:" + row.index
                    visible: text !== ""
                    width: parent.width
                    text: view.doingOf(row.s) || view.progressOf(row.s) || view.testsOf(row.s)
                    textFormat: Text.PlainText
                    wrapMode: Text.WordWrap
                    color: view.qv.cSub
                    font.pixelSize: view.qv.px(12)
                }
                // Why, in a line: a click opens the whole of it, as on the step.
                Item {
                    visible: !!row.s.reason && !row.isOpen
                    width: parent.width
                    height: reason.implicitHeight
                    Text {
                        id: reason
                        objectName: "queueStepReason:" + row.index
                        width: parent.width
                        text: row.s.reason || ""
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        color: view.qv.cSub
                        font.pixelSize: view.qv.px(12)
                    }
                    HoverHandler { enabled: row.more; cursorShape: Qt.PointingHandCursor }
                    TapHandler {
                        enabled: row.more
                        gesturePolicy: TapHandler.ReleaseWithinBounds
                        onPressedChanged: view.qv.press(pressed)
                        onTapped: view.toggle(row.s.key)
                    }
                }
                Repeater {
                    model: row.isOpen ? (row.s.checks || []) : []
                    delegate: Item {
                        id: check
                        required property var modelData
                        readonly property bool passed: modelData.state === "passed"
                        width: col.width
                        height: checkName.implicitHeight
                        Text {
                            id: checkName
                            width: parent.width - checkTime.width - view.qv.px(10)
                            text: (check.passed ? "✓ " : "✕ ") + check.modelData.name
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                            color: check.passed ? view.qv.cSub : view.qv.cDanger
                            font.pixelSize: view.qv.px(12)
                        }
                        Text {
                            id: checkTime
                            anchors.right: parent.right
                            text: check.modelData.ms === undefined ? "" : view.qv.elapsedText(check.modelData.ms)
                            color: view.qv.cSub
                            font.pixelSize: view.qv.px(12)
                        }
                    }
                }
                Loader {
                    active: row.isOpen && !!row.s.body
                    visible: active
                    width: parent.width
                    sourceComponent: QueueMarkdown {
                        objectName: "queueStepBody:" + row.index
                        qv: view.qv
                        directories: view.directories
                        text: row.s.body || ""
                        onOpenUrl: (url) => Qt.openUrlExternally(url)
                        onOpenFile: (path) => view.openFile(path)
                        onUnresolved: (link) => view.unresolved(link)
                    }
                }
            }
        }
    }
}
