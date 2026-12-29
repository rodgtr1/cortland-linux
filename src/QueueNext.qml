import QtQuick
import QtQuick.Controls

// Where a stack's (or loose item's) accepted work stands, and its one next
// step (docs/queue.md, "The next step"): the Needs you card and the item
// drawer show it the same way, from queuenext.h's nextStep. The PR it's
// about (a tap opens it) and where it goes, a headline in its tone, why,
// what remains (each phase or fix not on the PR or merged), and why no
// update is offered when none is. After a preview (Preview update), what
// it found. The action's button is the caller's.
// Under it, apart from what's accepted or on the PR, whether it merges into
// its target as both are now (docs/queue.md, "Merge readiness"): each file
// in conflict (on a card only how many: which is the tooltip's and the
// drawer's), or each check the combination fails, and its own button,
// which never publishes. While its check waits or runs, the card says so
// too, with how long it has run (counted here each second) and how long the
// last one took.
// `brief` (the sidebar's cards): the headline and a short why only where no
// button says what's next; the rest is the headline's tooltip, and the
// drawer, which isn't brief, has it all. `card`: a Needs you card, at any
// width. With no PR yet its headline says so, so why (the same again) is the
// headline's tooltip; and while its work has all of its target (`atTarget`)
// and merges cleanly, that part is the drawer's alone. With its PR open the
// card has the headline alone (CI running, CI failed, …); each of GitHub's
// checks is the drawer's.
Column {
    id: box
    property var qv
    property string unit
    property var next: null
    property bool readOnly: false
    property bool brief: false
    property bool card: false
    property bool atTarget: false
    readonly property var n: next || ({})
    readonly property var pr: n.pr || null
    // Its reason is the headline in more words, and the button is right there.
    readonly property bool plain: card && (n.status === "not_published" || prOpen) && !!n.label
    readonly property bool prOpen: n.status === "published"
    // A card whose headline is the merge's conflict: said once, with the files
    // in its tooltip.
    readonly property bool saysConflict: card && (n.merge || {}).state === "conflict" && n.headline === n.merge.headline
    // What its fix's agent is doing, under what it's fixing.
    readonly property var agent: qv.agentLine((qv.model.fixes || {})[unit], next)
    readonly property bool atWork: qv.agentAtWork(agent, next)
    // What a preview found, before Push to PR: always whole.
    readonly property bool previewed: !!n.label && !!qv.confirmPush && qv.confirmPush.stack === unit
    spacing: qv.px(4)

    Text {
        objectName: "queueNextPr:" + box.unit
        width: parent.width
        visible: !!box.pr
        text: box.pr ? [box.pr.label, box.pr.branch || "", box.n.onto && !(box.card && box.prOpen) ? qsTr("onto %1").arg(box.n.onto) : ""]
                       .filter(x => x).join(" · ") : ""
        color: box.qv.cText
        elide: Text.ElideMiddle
        font.pixelSize: box.qv.px(12)
        font.underline: hover.hovered
        HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: Qt.openUrlExternally(box.pr.url) }
    }
    Row {
        id: headlineRow
        width: parent.width
        spacing: box.qv.px(6)
        readonly property bool running: box.n.tone === "run"
        Rectangle {
            id: ciDot
            objectName: "queueNextRunningDot:" + box.unit
            visible: headlineRow.running
            anchors.verticalCenter: parent.verticalCenter
            width: box.qv.px(7)
            height: width
            radius: width / 2
            color: box.qv.cRunning
            SequentialAnimation on opacity {
                running: ciDot.visible
                loops: Animation.Infinite
                NumberAnimation { from: 1.0; to: 0.3; duration: 900; easing.type: Easing.InOutSine }
                NumberAnimation { from: 0.3; to: 1.0; duration: 900; easing.type: Easing.InOutSine }
            }
        }
        Text {
            objectName: "queueNextHeadline:" + box.unit
            width: parent.width - (ciDot.visible ? ciDot.width + headlineRow.spacing : 0)
            text: box.n.headline || ""
            color: box.atWork ? box.qv.cText : box.qv.toneOf(box.n.tone)
            wrapMode: Text.WordWrap
            font.pixelSize: box.qv.px(12)
            font.weight: Font.Medium
            HoverHandler { id: headlineHover; enabled: box.brief || box.plain || box.saysConflict }
            ToolTip.visible: headlineHover.hovered && ToolTip.text.length > 0
            ToolTip.delay: 600
            ToolTip.text: box.saysConflict ? merge.details
                : !(box.brief || box.plain) ? ""
                : [box.n.reason || ""].concat((box.n.remains || []).map(r => "• " + r.line)).filter(x => x).join("\n")
        }
    }
    QueueAgentLine {
        objectName: "queueNextAgent:" + box.unit
        width: parent.width
        qv: box.qv
        line: box.agent
    }
    Text {
        objectName: "queueNextWhy:" + box.unit
        width: parent.width
        visible: text.length > 0 && !box.plain && !(box.brief && (box.n.label || note.text))
        text: box.n.reason || ""
        color: box.qv.cSub
        wrapMode: Text.WordWrap
        maximumLineCount: box.brief ? 2 : 100
        elide: Text.ElideRight
        font.pixelSize: box.qv.px(12)
        HoverHandler { id: whyHover }
        ToolTip.visible: whyHover.hovered && truncated
        ToolTip.delay: 600
        ToolTip.text: text
    }
    Repeater {
        model: box.brief ? [] : box.n.remains || []
        delegate: Text {
            required property var modelData
            objectName: "queueNextRemains:" + modelData.id
            width: box.width
            text: "• " + modelData.line
            color: modelData.in === "not_accepted" ? box.qv.cSub : box.qv.cBlocked
            wrapMode: Text.WordWrap
            font.pixelSize: box.qv.px(12)
        }
    }
    Text {
        id: note
        objectName: "queueNextNote:" + box.unit
        width: parent.width
        visible: text.length > 0
        text: box.previewed ? box.qv.confirmPush.note : (box.n.note || "")
        // Checks GitHub stopped: what that means, all of it, and no warning
        // while Re-run CI can be clicked.
        readonly property bool stopped: box.n.action === "rerun_ci" && !box.previewed
        color: stopped && box.n.enabled ? box.qv.cText : box.qv.cBlocked
        wrapMode: Text.WordWrap
        maximumLineCount: box.brief && !box.previewed && !stopped ? 2 : 100
        elide: Text.ElideRight
        font.pixelSize: box.qv.px(12)
        HoverHandler { id: noteHover }
        ToolTip.visible: noteHover.hovered && truncated
        ToolTip.delay: 600
        ToolTip.text: text
    }

    // GitHub's checks on the PR, those that failed first; a tap opens one.
    Column {
        id: ci
        objectName: "queueCi:" + box.unit
        readonly property var checks: (box.n.ci || {}).checks || []
        visible: !box.card && checks.length > 0
        width: parent.width
        topPadding: box.qv.px(6)
        spacing: box.qv.px(4)
        Text {
            width: parent.width
            text: qsTr("GitHub checks")
            color: box.qv.cSub
            font.pixelSize: box.qv.px(12)
            font.weight: Font.Medium
        }
        Repeater {
            model: ci.visible ? ci.checks : []
            delegate: Text {
                id: check
                required property var modelData
                required property int index
                objectName: "queueCiCheck:" + index
                width: ci.width
                text: "• " + modelData.name + ": " + modelData.summary
                textFormat: Text.PlainText
                color: modelData.state === "fail" ? box.qv.cBlocked : modelData.state === "pass" ? box.qv.cText : box.qv.cSub
                wrapMode: Text.Wrap
                font.pixelSize: box.qv.px(12)
                font.underline: !!modelData.url && checkHover.hovered
                HoverHandler { id: checkHover; enabled: !!check.modelData.url; cursorShape: Qt.PointingHandCursor }
                TapHandler { enabled: !!check.modelData.url; onTapped: Qt.openUrlExternally(check.modelData.url) }
            }
        }
    }

    Column {
        id: merge
        objectName: "queueMerge:" + box.unit
        readonly property var m: box.n.merge || ({})
        // "name: what happened" for each check that didn't pass.
        readonly property var failing: (m.checks || []).map(c => c.name + ": " + (c.reason || c.state))
        // A conflict on a card is one line, the rest in its tooltip.
        readonly property bool folded: box.brief || (box.card && m.state === "conflict")
        readonly property var fileLines: (m.files || []).map(f => f.line)
        readonly property string why: [m.reason, m.note].filter(x => x).join("\n")
        readonly property string details: fileLines.map(l => "• " + l).concat(why).join("\n")
        // Something to act on, or not known: a conflict, a check that failed
        // or couldn't finish (unchecked, with when it was tried).
        readonly property bool pressing: ["conflict", "failed", "unknown"].includes(m.state)
                                         || (m.state === "unchecked" && !!m.checked_at)
        // A check you started, waiting its turn or running: always said.
        readonly property bool going: m.state === "checking" || m.state === "waiting"
        // How long it has run, counted here from when its checks began
        // (cortlandd says so once, and again only as each command starts).
        readonly property real startedMs: m.state === "checking" && m.started ? Date.parse(m.started) : NaN
        property real nowMs: Date.now()
        readonly property string elapsed: isNaN(startedMs) ? "" : box.qv.elapsedText(nowMs - startedMs)
        onStartedMsChanged: nowMs = Date.now()
        Timer {
            interval: 1000
            repeat: true
            running: merge.visible && !isNaN(merge.startedMs)
            onTriggered: merge.nowMs = Date.now()
        }
        // A card whose headline is the conflict has said it. With its PR open
        // GitHub checks the two combined: only a check you ran that failed is news.
        visible: !!box.n.merge && !box.saysConflict && (!box.card || going || (box.prOpen ? m.state === "failed" : !box.atTarget || pressing))
        width: parent.width
        topPadding: box.qv.px(6)
        spacing: box.qv.px(4)

        Text {
            objectName: "queueMergeHeadline:" + box.unit
            width: parent.width
            // The headline above can be this one: said once.
            visible: text.length > 0 && text !== box.n.headline
            text: merge.m.headline || ""
            color: box.qv.toneOf(merge.m.tone)
            wrapMode: Text.WordWrap
            font.pixelSize: box.qv.px(12)
            font.weight: Font.Medium
            HoverHandler { id: mergeHover; enabled: merge.folded }
            ToolTip.visible: mergeHover.hovered && merge.why.length > 0
            ToolTip.delay: 600
            ToolTip.text: merge.folded ? merge.details : ""
        }
        // While it waits or runs: for how long so far, and what to expect.
        Text {
            objectName: "queueMergeProgress:" + box.unit
            width: parent.width
            visible: merge.going && text.length > 0
            readonly property string expected: merge.m.expected || ""
            text: !merge.elapsed ? expected
                : qsTr("%1 so far").arg(merge.elapsed) + (expected ? " · " + expected.charAt(0).toLowerCase() + expected.slice(1) : "")
            color: box.qv.cSub
            wrapMode: Text.WordWrap
            font.pixelSize: box.qv.px(12)
        }
        // The drawer's, while a command runs: its last line of output
        // (cortlandd sends a new one at most once a second, as an event of
        // its own, not a refresh), and Show output for all it has printed so
        // far (its last 200 KB). Plain text: what a check prints is data.
        readonly property bool printing: !box.card && !box.brief && m.state === "checking" && (m.step_index || 0) > 0
        readonly property int stepIndex: m.step_index || 0
        property string liveLine: ""
        readonly property string lastLine: liveLine || m.line || ""
        property bool showOutput: false
        property var output: null  // queue_merge_output's answer, as last asked
        onStepIndexChanged: liveLine = ""
        onPrintingChanged: if (!printing) { showOutput = false; output = null; liveLine = "" }
        function fetchOutput() {
            const unit = box.unit
            box.qv.ask("queue_merge_output", unit, {}, res => { if (box.unit === unit && merge.showOutput) merge.output = res })
        }
        Connections {
            target: box.qv.model
            // A view with no QueueModel of its own (the app's tests) has none to hear.
            ignoreUnknownSignals: true
            function onMergeLine(l) {
                if (!merge.printing || l.unit !== box.unit || l.head !== merge.m.head || l.step_index !== merge.stepIndex) return
                merge.liveLine = l.line || ""
                if (merge.showOutput) merge.fetchOutput()
            }
        }
        Text {
            objectName: "queueMergeOutputLine:" + box.unit
            width: parent.width
            visible: merge.printing && text.length > 0
            text: merge.lastLine
            textFormat: Text.PlainText
            elide: Text.ElideRight
            maximumLineCount: 1
            color: box.qv.cSub
            font.family: box.qv.mono
            font.pixelSize: box.qv.px(11)
        }
        QueueButton {
            objectName: "queueMergeShowOutput:" + box.unit
            qv: box.qv
            size: 28
            shown: merge.printing
            text: merge.showOutput ? qsTr("Hide output") : qsTr("Show output")
            onClicked: {
                merge.showOutput = !merge.showOutput
                if (merge.showOutput) merge.fetchOutput()
                else merge.output = null
            }
            ToolTip.visible: hovered
            ToolTip.delay: 600
            ToolTip.text: qsTr("What the running step has printed so far (its last 200 KB)")
        }
        // As a failed check's output is shown: read only, selectable, plain.
        Rectangle {
            objectName: "queueMergeOutput:" + box.unit
            visible: merge.showOutput && merge.printing
            width: parent.width
            height: visible ? Math.min(outputText.implicitHeight + 16, box.qv.px(320)) : 0
            radius: 8
            color: appTheme.background
            Flickable {
                id: outputFlick
                anchors.fill: parent
                anchors.margins: 8
                clip: true
                contentWidth: width
                contentHeight: outputText.implicitHeight
                boundsBehavior: Flickable.StopAtBounds
                // Kept at the end as more comes, unless scrolled up to read.
                property bool atEnd: true
                onMovementEnded: atEnd = contentY >= contentHeight - height - 4
                onContentHeightChanged: if (atEnd) contentY = Math.max(0, contentHeight - height)
                ScrollBar.vertical: ScrollBar {}
                TextEdit {
                    id: outputText
                    objectName: "queueMergeOutputText:" + box.unit
                    width: outputFlick.width
                    readOnly: true
                    selectByMouse: true
                    textFormat: TextEdit.PlainText
                    wrapMode: TextEdit.WrapAnywhere
                    readonly property var o: merge.output || ({})
                    text: !merge.output ? qsTr("Reading the output\u2026")
                        : !(o.output || "").length ? qsTr("(no output yet)")
                        : (o.cut ? qsTr("(earlier output cut: the last 200 KB)") + "\n" : "") + o.output
                    color: box.qv.cSub
                    font.family: box.qv.mono
                    font.pixelSize: box.qv.px(11)
                }
            }
        }
        Repeater {
            model: (merge.folded ? [] : merge.fileLines).concat(merge.failing)
            delegate: Text {
                required property var modelData
                required property int index
                objectName: "queueMergeLine:" + index
                width: merge.width
                text: "• " + modelData
                textFormat: Text.PlainText
                color: box.qv.cBlocked
                wrapMode: Text.Wrap
                font.pixelSize: box.qv.px(12)
            }
        }
        Text {
            objectName: "queueMergeWhy:" + box.unit
            width: parent.width
            visible: !merge.folded && text.length > 0
            text: merge.why
            color: box.qv.cSub
            wrapMode: Text.WordWrap
            font.pixelSize: box.qv.px(12)
        }
        QueueButton {
            objectName: "queueMergeAction:" + box.unit
            qv: box.qv
            size: 32
            maxWidth: parent.width
            // The caller's button is this one already: one is enough. Read
            // only (a past run's drawer, where work ready for its PR is too)
            // it still checks: that changes no item or branch.
            readonly property bool fixes: merge.m.action === "start_fix" || merge.m.action === "go_to_agent"
            visible: !(box.readOnly && fixes) && !!merge.m.action && merge.m.action !== box.n.action
            enabled: !fixes || !box.qv.prBusy(box.unit)
            text: merge.m.label || ""
            onClicked: box.qv.runMerge(box.unit, merge.m)
            ToolTip.visible: hovered && merge.m.action === "check"
            ToolTip.delay: 600
            ToolTip.text: qsTr("Run the checks on the accepted commit and %1 combined, in a checkout of their own. Moves no branch, and pushes and merges nothing.")
                .arg(merge.m.target_branch || "")
        }
    }
}
