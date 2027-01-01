import QtQuick

// An item's steps in order, each with how long it took (docs/queue.md, "The
// timeline"), from queue_show's `timeline`: what's done, sent back or waited
// for, what goes on now, and what comes next. A step with more to say (the
// whole feedback, a report, each check) opens on a click, as a line of
// earlier rounds does. Each has a drawn mark for its state, and a line joins
// the marks.
Column {
    id: view
    property var qv
    property var timeline: null
    property var item: ({})
    property var directories: []
    // What it's drawn on: the color of the check or cross inside a mark.
    property color ground: appTheme.mantle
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
        const far = progress && s.doing && doing.text === s.doing.text ? " · " + progress : ""
        const ms = doing.since ? Math.max(nowMs, Date.now()) - Date.parse(doing.since) : 0
        return doing.text + far + (ms < 60000 ? "" : " · " + qv.stepTime(ms))
    }
    // Under a finished turn: "22m of it running tests".
    function testsOf(s) { return s.tests_ms ? qsTr("%1 of it running tests").arg(qv.stepTime(s.tests_ms)) : "" }
    // Its mark: "done" and "failed" are 20 px discs, "now" a dot with a ring
    // around it, "next" a hollow ring, "fold" a chevron, and the rest (a wait,
    // or a state this window doesn't know) a plain dot.
    function markOf(s) { return ["done", "failed", "now", "next", "fold"].includes(s.state) ? s.state : "wait" }
    // An even size, so marks of every size share one center.
    function even(n) { return Math.max(2, 2 * Math.round(n * qv.s / 2)) }
    readonly property real markSize: even(20)
    readonly property real dotSize: even(12)
    function tone(s) {
        return s.state === "done" ? qv.cDone : s.state === "failed" ? qv.cDanger : s.state === "now" ? qv.tone(item.role) : qv.cSub
    }

    // The desktop asks for less motion (Qt.ReducedMotion; no preference is 0).
    // Qt says so from 6.12 on, and has no such property before.
    property bool still: {
        const hints = Qt.styleHints.accessibility
        return !!hints && !!hints.motionPreference
    }
    // The ring around what goes on now. Here and not in its row, which each
    // refresh makes anew: the pulse would start over.
    property real pulse: 1
    readonly property bool pulsing: visible && !still && rows.some(r => r.step.state === "now")
                                    && Window.visibility !== Window.Hidden && Window.visibility !== Window.Minimized
    SequentialAnimation on pulse {
        running: view.pulsing
        loops: Animation.Infinite
        onRunningChanged: if (!running) view.pulse = 1
        NumberAnimation { from: 1; to: 0.3; duration: 1200; easing.type: Easing.InOutSine }
        NumberAnimation { from: 0.3; to: 1; duration: 1200; easing.type: Easing.InOutSine }
    }

    width: parent ? parent.width : 0
    spacing: qv.px(16)

    Repeater {
        id: repeater
        // Moves as rows are made, for the lines, which look up the next one.
        property int made: 0
        onItemAdded: ++made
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
            height: Math.max(firstHeight, col.y + col.implicitHeight)
            // The mark is level with the first line of text.
            readonly property real lineHeight: words.implicitHeight / Math.max(1, words.lineCount)
            readonly property real firstHeight: Math.max(view.markSize, Math.ceil(lineHeight))
            readonly property real markY: Math.round(firstHeight / 2)
            readonly property string kind: view.markOf(s)
            readonly property color ink: view.tone(s)
            // From the mark's center to its edge.
            readonly property real markRadius: (kind === "done" || kind === "failed" || kind === "now" ? view.markSize : view.dotSize) / 2
            // The step after it in the same column, past an open fold's own;
            // null after the last.
            readonly property Item after: {
                repeater.made
                for (let i = index + 1; i < view.rows.length; ++i) {
                    if (view.rows[i].depth < modelData.depth) return null
                    if (view.rows[i].depth === modelData.depth) return repeater.itemAt(i)
                }
                return null
            }
            Rectangle {
                objectName: "queueStepLine:" + row.index
                readonly property real gap: view.qv.px(3)
                visible: !!row.after
                x: (view.markSize - width) / 2
                y: row.markY + row.markRadius + gap
                width: view.qv.px(2)
                height: row.after ? Math.max(0, row.after.y + row.after.markY - row.after.markRadius - gap - row.y - y) : 0
                color: view.qv.cLine
            }
            Item {
                id: mark
                objectName: "queueStepMark:" + row.index
                readonly property string kind: row.kind
                y: row.markY - height / 2
                width: view.markSize
                height: view.markSize
                Rectangle {
                    objectName: "queueStepRing:" + row.index
                    visible: row.kind === "now"
                    anchors.fill: parent
                    radius: width / 2
                    color: row.ink
                    opacity: 0.35 * view.pulse
                }
                Rectangle {
                    objectName: "queueStepDisc:" + row.index
                    visible: row.kind !== "fold"
                    anchors.centerIn: parent
                    width: row.kind === "done" || row.kind === "failed" ? view.markSize : view.dotSize
                    height: width
                    radius: width / 2
                    color: row.kind === "next" ? "transparent" : row.ink
                    border.width: row.kind === "next" ? Math.max(1, view.qv.px(2)) : 0
                    border.color: row.ink
                }
                VectorIcon {
                    objectName: "queueStepIcon:" + row.index
                    visible: svg !== ""
                    anchors.centerIn: parent
                    width: view.even(14)
                    height: width
                    svg: row.kind === "done" ? '<path d="M5 12.5l4.5 4.5L19 7.5"/>'
                       : row.kind === "failed" ? '<path d="M6.5 6.5l11 11M17.5 6.5l-11 11"/>'
                       : row.kind !== "fold" ? ""
                       : row.isOpen ? '<path d="M6 9l6 6 6-6"/>' : '<path d="M9 6l6 6-6 6"/>'
                    color: row.kind === "fold" ? row.ink : view.ground
                    strokeWidth: 3.2
                }
            }
            Column {
                id: col
                x: view.markSize + view.qv.px(12)
                y: Math.max(0, Math.round(row.markY - row.lineHeight / 2))
                width: parent.width - x
                spacing: view.qv.px(3)
                Item {
                    id: head
                    // Narrow with large text, the time goes under the words,
                    // which would have no room beside it.
                    readonly property bool stacked: time.text !== "" && width - time.width - view.qv.px(10) < view.qv.px(80)
                    width: parent.width
                    height: stacked ? time.y + time.implicitHeight : Math.max(words.implicitHeight, time.implicitHeight)
                    Accessible.role: row.more ? Accessible.Button : Accessible.StaticText
                    Accessible.name: words.text + (time.text ? ", " + time.text : "")
                    Accessible.onPressAction: if (row.more) view.toggle(row.s.key)
                    Text {
                        id: words
                        objectName: "queueStepText:" + row.index
                        width: head.stacked ? parent.width : parent.width - time.width - view.qv.px(10)
                        text: row.s.text || ""
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: row.s.state === "next" || row.s.state === "fold" || row.s.state === "wait" ? view.qv.cSub : view.qv.cText
                        font.pixelSize: view.qv.px(13)
                        font.weight: row.s.state === "now" ? Font.DemiBold : Font.Normal
                        font.underline: row.more && hover.hovered
                    }
                    Text {
                        id: time
                        objectName: "queueStepTime:" + row.index
                        x: head.stacked ? 0 : parent.width - width
                        y: head.stacked ? words.implicitHeight : 0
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
                    wrapMode: Text.Wrap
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
                        wrapMode: Text.Wrap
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
