import QtQuick
import QtQuick.Controls
import Cortland

// A plan an agent proposed (docs/queue.md, "Proposed plans"), previewed at the
// top of the queue panel before anything is added: its phases on a track (the
// tracks' own stations, from QueueView's `diagram`), each phase's spec and
// done-when, and the worker and reviewer each will get. Those are the
// person's to set, so here they're chips: one click picks one, and what the
// agent suggested is marked "suggested by the agent". One "how hands-off"
// choice sets the review mode and when each phase starts (and, overnight,
// marks every phase ready on Add); the review mode and the sandbox can be
// set on their own too.
//
// Add turns it into items as `queue add` would, with these choices; Change
// sends a short message to the proposing pane (disabled once it's closed);
// Discard removes it.
Rectangle {
    id: card
    property var qv
    property var proposal: ({})
    // QueueView's track drawing: an Item given `stations` through its Loader.
    property Component diagram

    readonly property var phases: proposal.phases || []
    readonly property var modes: proposal.modes || []
    readonly property bool paneOpen: !!proposal.pane_open

    // The person's choices; a new proposal starts over from its defaults.
    property string mode: "check"
    property string review: "suggest"
    property bool sandbox: true
    property var workers: []
    property var reviewers: []
    property bool changing: false
    property bool busy: false
    property string message: ""
    property bool messageIsError: false
    property string shownId: ""

    function modeOf(key) { return modes.find(m => m.key === key) || ({}) }
    function reset() {
        mode = proposal.hands_off || "check"
        review = modeOf(mode).review || proposal.default_review || "suggest"
        sandbox = true
        // An agent's suggestion starts picked only when Cortland lists it; any
        // other command waits, written out, for the person to pick it.
        const pick = cmd => (cmd && listed(cmd)) ? cmd : ""
        workers = phases.map(p => pick(p.suggested && p.suggested.worker))
        reviewers = phases.map(p => pick(p.suggested && p.suggested.review_by))
        changing = false
        message = ""
    }
    onProposalChanged: if ((proposal.id || "") !== shownId) { shownId = proposal.id || ""; reset() }
    Component.onCompleted: { shownId = proposal.id || ""; reset() }

    function chooseMode(key) {
        mode = key
        const m = modeOf(key)
        if (m.review) review = m.review
    }
    function setAt(list, i, value) { const l = list.slice(); l[i] = value; return l }

    // "claude --model opus" → "opus"; "agy --model gemini-4-neon-medium -i" → "gemini-4-neon-medium".
    function short(cmd) {
        const w = String(cmd || "").split(/\s+/).filter(x => x.length > 0)
        for (let i = 0; i + 1 < w.length; ++i) if (w[i] === "--model" || w[i] === "-m") return w[i + 1]
        return w.length ? w[0].split("/").pop() : ""
    }
    function workerOf(i) { return workers[i] || proposal.default_worker || "claude" }
    function reviewerOf(i) {
        if (review === "off") return ""
        if (reviewers[i]) return reviewers[i]
        const auto = proposal.auto_reviewer || {}
        return auto[workerOf(i)] || proposal.default_reviewer || ""
    }
    // Whether a command is one Cortland offers: [queue]'s default or reviewer,
    // or an installed choice. Anything else came from the agent alone.
    function listed(cmd) {
        if (!cmd) return true
        if (cmd === proposal.default_worker || cmd === proposal.default_reviewer) return true
        if ((proposal.choices || []).indexOf(cmd) >= 0) return true
        const auto = proposal.auto_reviewer || {}
        return Object.keys(auto).some(k => auto[k] === cmd)
    }
    // How a command reads in the preview: short for a listed one, whole for
    // anything else, so an agent's "sh -c … --model opus" can't pass as "opus".
    function shown(cmd) { return listed(cmd) ? short(cmd) : String(cmd) }
    // A picker's chips: [queue]'s default, the installed choices, and what the
    // agent suggested when it's none of those, written out in full.
    function options(suggested, defaultText) {
        const out = [{ value: "", text: defaultText }]
        for (const c of proposal.choices || []) out.push({ value: c, text: short(c), tip: c })
        if (suggested && !out.some(o => o.value === suggested))
            out.push({ value: suggested, text: String(suggested), unlisted: true,
                       tip: qsTr("Not one of Cortland's choices. Runs exactly: %1").arg(suggested) })
        return out
    }
    readonly property var stations: phases.map((p, i) => ({
        id: "",
        label: p.label,
        title: p.title,
        state: "proposed",
        role: mode === "overnight" ? "waiting" : "draft",
        dot: mode === "overnight" ? "ring" : "dashed",
        status: shown(workerOf(i)) + (review === "off" ? qsTr(" · no review") : qsTr(" · reviewed by %1").arg(shown(reviewerOf(i))))
    }))

    function add() {
        busy = true
        message = ""
        qv.model.request({
            action: "queue_proposal_add", id: proposal.id, mode: mode, review: review, sandbox: sandbox,
            phases: phases.map((p, i) => ({ worker: workers[i] || "", review_by: reviewers[i] || "" }))
        }, (ok, res) => {
            busy = false
            if (!ok) { message = res; messageIsError = true; return }
            const n = (res.items || [res.id]).length
            qv.say(mode === "overnight" ? qsTr("Added %1 and marked ready: Start runner to run it.").arg(n === 1 ? qsTr("1 item") : qsTr("%1 phases").arg(n))
                                        : qsTr("Added %1 as drafts.").arg(n === 1 ? qsTr("1 item") : qsTr("%1 phases").arg(n)))
        })
    }
    function sendChange() {
        busy = true
        qv.model.request({ action: "queue_proposal_change", id: proposal.id, text: changeText.text }, (ok, res) => {
            busy = false
            if (!ok) { message = res; messageIsError = true; return }
            changing = false
            changeText.text = ""
            message = qsTr("Sent to the agent. Its revised plan replaces this one.")
            messageIsError = false
        })
    }
    function discard() {
        qv.model.request({ action: "queue_proposal_discard", id: proposal.id }, (ok, res) => {
            if (!ok) { message = res; messageIsError = true }
        })
    }

    objectName: "queueProposal:" + (proposal.id || "")
    implicitHeight: col.implicitHeight + 2 * col.y
    radius: qv.px(14)
    color: qv.cCard
    border.width: 1
    border.color: Qt.rgba(qv.cNeeds.r, qv.cNeeds.g, qv.cNeeds.b, 0.55)

    // A row of one-click choices.
    component Chips: Flow {
        id: chips
        property var options: []        // [{value, text, tip?, unlisted?}]
        property var value
        property var suggested          // marked "suggested by the agent"
        signal picked(var value)
        width: parent ? parent.width : 0
        spacing: card.qv.px(6)
        Repeater {
            model: chips.options
            delegate: Rectangle {
                id: chip
                required property var modelData
                readonly property bool on: modelData.value === chips.value
                readonly property bool fromAgent: chips.suggested !== undefined && chips.suggested !== ""
                                                  && modelData.value === chips.suggested
                objectName: "queueChip:" + String(modelData.value)
                implicitWidth: chipRow.implicitWidth + card.qv.px(20)
                implicitHeight: Math.max(card.qv.px(26), chipRow.implicitHeight + card.qv.px(8))
                radius: Math.min(height / 2, card.qv.px(13))
                color: on ? Qt.rgba(card.qv.cNeeds.r, card.qv.cNeeds.g, card.qv.cNeeds.b, 0.18)
                          : chipHover.hovered ? card.qv.cLine : "transparent"
                border.width: 1
                border.color: on ? card.qv.cNeeds : card.qv.cBorder
                Row {
                    id: chipRow
                    anchors.centerIn: parent
                    spacing: card.qv.px(5)
                    Text {
                        id: chipText
                        objectName: "queueChipText"
                        // Keep long chip labels inside narrow sidebars instead
                        // of overflowing past the card edge.
                        readonly property real room: Math.max(0, chips.width - card.qv.px(24))
                        width: room > 0 && implicitWidth > room ? room : implicitWidth
                        wrapMode: chip.modelData.unlisted ? Text.WrapAnywhere : Text.WordWrap
                        anchors.verticalCenter: parent.verticalCenter
                        text: chip.modelData.text
                        textFormat: Text.PlainText
                        color: chip.on ? card.qv.cText : card.qv.cSub
                        font.pixelSize: card.qv.px(12)
                        font.family: chip.modelData.unlisted ? card.qv.mono : Qt.application.font.family
                        font.weight: chip.on ? Font.DemiBold : Font.Normal
                    }
                    Text {  // the agent's suggestion
                        visible: chip.fromAgent
                        anchors.verticalCenter: parent.verticalCenter
                        text: "✦"
                        color: card.qv.cNeeds
                        font.pixelSize: card.qv.px(10)
                    }
                }
                HoverHandler { id: chipHover; cursorShape: Qt.PointingHandCursor }
                TapHandler {
                    gesturePolicy: TapHandler.ReleaseWithinBounds
                    onPressedChanged: card.qv.press(pressed)
                    onTapped: chips.picked(chip.modelData.value)
                }
                ToolTip.visible: chipHover.hovered && (chip.fromAgent || !!chip.modelData.tip)
                ToolTip.delay: 400
                // Escaped and spaces kept: a command's own markup or spacing
                // can't change what the tooltip shows.
                ToolTip.text: "<html><span style='white-space:pre-wrap'>" + card.qv.esc(
                                  chip.fromAgent ? qsTr("Suggested by the agent") + (chip.modelData.tip ? " · " + chip.modelData.tip : "")
                                                 : (chip.modelData.tip || "")) + "</span></html>"
            }
        }
    }
    component Label: Text {
        color: card.qv.cSub
        font.pixelSize: card.qv.px(12)
        font.weight: Font.DemiBold
    }

    Column {
        id: col
        x: qv.px(qv.narrow ? 14 : 20)
        y: qv.px(qv.narrow ? 12 : 18)
        width: parent.width - 2 * x
        spacing: qv.px(14)

        // Who proposed it, and what.
        Column {
            width: parent.width
            spacing: qv.px(6)
            Row {
                width: parent.width
                spacing: qv.px(8)
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    width: qv.px(7); height: width; radius: width / 2
                    color: qv.cNeeds
                }
                Text {
                    objectName: "queueProposalWhere:" + (card.proposal.id || "")
                    width: parent.width - qv.px(15)
                    elide: Text.ElideRight
                    textFormat: Text.StyledText
                    text: (qv.repoLabel ? qv.esc(qv.repoLabel) + " · " : "") + qsTr("Proposed plan") + "<font color='" + qv.cSub + "'> · "
                          + (card.phases.length === 1 ? qsTr("1 item") : qsTr("%1 phases").arg(card.phases.length))
                          + " · " + (card.paneOpen ? qsTr("from %1").arg(qv.esc(card.proposal.pane_label || qsTr("an agent")))
                                                   : qsTr("its agent's pane is closed")) + "</font>"
                    color: qv.cNeeds
                    font.pixelSize: qv.px(12)
                    font.weight: Font.Medium
                    HoverHandler { id: planTermsHover }
                    ToolTip.visible: planTermsHover.hovered
                    ToolTip.delay: 600
                    ToolTip.text: card.phases.length === 1 ? qv.termTip("item")
                                                           : qv.termTip("stack") + "\n" + qv.termTip("phase")
                }
            }
            Text {
                width: parent.width
                text: card.proposal.title || ""
                color: qv.cText
                wrapMode: Text.WordWrap
                font.pixelSize: qv.px(qv.narrow ? 15 : 18)
                font.weight: Font.DemiBold
            }
            Text {
                width: parent.width
                text: qsTr("Nothing is queued until you click Add. Choose who works and who reviews each phase, and how hands-off it runs.")
                color: qv.cSub
                wrapMode: Text.WordWrap
                font.pixelSize: qv.px(12)
            }
            QueueMarkdown {
                visible: (card.proposal.intro || "").length > 0
                qv: card.qv
                text: card.proposal.intro || ""
                directories: [qv.model.root]
                onOpenFile: path => qv.openFile(path)
            }
        }

        // The stack diagram: its phases in order, as they'll be on a track.
        Flickable {
            width: parent.width
            height: diagramLoader.implicitHeight + 8
            contentWidth: diagramLoader.implicitWidth
            flickableDirection: Flickable.HorizontalFlick
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            interactive: contentWidth > width
            Loader {
                id: diagramLoader
                y: 2
                property var stations: card.stations
                sourceComponent: card.diagram
            }
        }

        // How hands-off, then the review mode and the sandbox.
        Column {
            width: parent.width
            spacing: qv.px(8)
            Label { text: qsTr("How hands-off") }
            Chips {
                objectName: "queueProposalModes"
                options: card.modes.map(m => ({ value: m.key, text: m.label }))
                value: card.mode
                onPicked: v => card.chooseMode(v)
            }
            Text {
                width: parent.width
                text: card.modeOf(card.mode).detail || ""
                color: qv.cSub
                wrapMode: Text.WordWrap
                font.pixelSize: qv.px(12)
            }
            Grid {
                width: parent.width
                columns: qv.narrow ? 1 : 2
                columnSpacing: qv.px(18)
                rowSpacing: qv.px(8)
                topPadding: qv.px(4)
                readonly property real colWidth: qv.narrow ? width : (width - columnSpacing) / 2
                Column {
                    width: parent.colWidth
                    spacing: qv.px(6)
                    Label { text: qsTr("Review") }
                    Chips {
                        objectName: "queueProposalReview"
                        options: [{ value: "suggest", text: qsTr("suggest"), tip: qsTr("The reviewer's verdict is drafted for you") },
                                  { value: "send_back", text: qsTr("send back"), tip: qsTr("It may send work back by itself; accepting stays yours") },
                                  { value: "accept", text: qsTr("accept"), tip: qsTr("It may also accept (never merges)") },
                                  { value: "off", text: qsTr("off"), tip: qsTr("No agent review") }]
                        value: card.review
                        onPicked: v => card.review = v
                    }
                }
                Column {
                    width: parent.colWidth
                    spacing: qv.px(6)
                    Label { text: qsTr("Sandbox") }
                    Chips {
                        objectName: "queueProposalSandbox"
                        options: [{ value: true, text: qsTr("on"), tip: qsTr("Workers write only their worktree") },
                                  { value: false, text: qsTr("off"), tip: qsTr("Workers run with your full access") }]
                        value: card.sandbox
                        suggested: card.phases.some(p => p.suggested && p.suggested.sandbox === false) ? false : undefined
                        onPicked: v => card.sandbox = v
                    }
                }
            }
        }

        // Each phase: its spec, done-when, worker and reviewer.
        Repeater {
            model: card.phases
            delegate: Column {
                id: phase
                required property var modelData
                required property int index
                readonly property var sug: modelData.suggested || ({})
                width: col.width
                spacing: qv.px(8)
                Rectangle { width: parent.width; height: 1; color: qv.cLine }
                Text {
                    width: parent.width
                    topPadding: qv.px(4)
                    text: phase.modelData.label
                    color: qv.cText
                    wrapMode: Text.WordWrap
                    font.pixelSize: qv.px(14)
                    font.weight: Font.DemiBold
                    HoverHandler { id: phaseTermHover; enabled: card.phases.length > 1 }
                    ToolTip.visible: phaseTermHover.hovered
                    ToolTip.delay: 600
                    ToolTip.text: qv.termTip("phase")
                }
                QueueMarkdown {
                    qv: card.qv
                    text: phase.modelData.body || ""
                    directories: [qv.model.root]
                    onOpenFile: path => qv.openFile(path)
                }
                Text {
                    width: parent.width
                    textFormat: Text.StyledText
                    wrapMode: Text.WordWrap
                    text: "<font color='" + qv.cText + "'>" + qsTr("Done when:") + "</font> "
                          + qv.esc(phase.modelData.done_when === "verify" ? qsTr("the checks pass and the work is committed")
                                                                          : phase.modelData.done_when)
                    color: qv.cSub
                    font.pixelSize: qv.px(12)
                }
                Text {
                    objectName: "queueProposalPaths:" + phase.index
                    visible: (phase.modelData.paths || []).length > 0
                    width: parent.width
                    textFormat: Text.StyledText
                    wrapMode: Text.Wrap
                    text: "<font color='" + qv.cText + "'>" + qsTr("Plans to change:") + "</font> "
                          + qv.esc((phase.modelData.paths || []).join(", "))
                    color: qv.cSub
                    font.pixelSize: qv.px(12)
                }
                Text {
                    objectName: "queueProposalMerged"
                    visible: phase.modelData.after_mode === "merged"
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: qsTr("Starts once what it's after is merged, whichever hands-off mode you choose.")
                    color: qv.cSub
                    font.pixelSize: qv.px(12)
                }
                Text {
                    objectName: "queueProposalWeakened:" + phase.index
                    visible: phase.sug.weakened_tests === "allow"
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: qsTr("The agent asks for weakened_tests: allow, so an agent could accept deleted or skipped tests. Adding it leaves that out: to allow it, add it to the item's file, then mark it ready.")
                    color: qv.cNeeds
                    font.pixelSize: qv.px(12)
                }
                Grid {
                    width: parent.width
                    columns: qv.narrow ? 1 : 2
                    columnSpacing: qv.px(18)
                    rowSpacing: qv.px(8)
                    readonly property real colWidth: qv.narrow ? width : (width - columnSpacing) / 2
                    Column {
                        width: parent.colWidth
                        spacing: qv.px(6)
                        Label {
                            text: qsTr("Worker") + (card.workers[phase.index] && card.workers[phase.index] === phase.sug.worker
                                                    ? "  <font color='" + qv.cNeeds + "'>" + qsTr("✦ suggested by the agent") + "</font>" : "")
                            textFormat: Text.StyledText
                        }
                        Chips {
                            objectName: "queueProposalWorker:" + phase.index
                            options: card.options(phase.sug.worker, qsTr("default (%1)").arg(card.short(card.proposal.default_worker || "claude")))
                            value: card.workers[phase.index] || ""
                            suggested: phase.sug.worker
                            onPicked: v => card.workers = card.setAt(card.workers, phase.index, v)
                        }
                    }
                    Column {
                        width: parent.colWidth
                        spacing: qv.px(6)
                        opacity: card.review === "off" ? 0.45 : 1
                        Label {
                            text: qsTr("Reviewer") + (card.reviewers[phase.index] && card.reviewers[phase.index] === phase.sug.review_by
                                                      ? "  <font color='" + qv.cNeeds + "'>" + qsTr("✦ suggested by the agent") + "</font>" : "")
                            textFormat: Text.StyledText
                        }
                        Chips {
                            objectName: "queueProposalReviewer:" + phase.index
                            options: card.options(phase.sug.review_by, qsTr("auto (%1)").arg(card.short(
                                (card.proposal.auto_reviewer || {})[card.workerOf(phase.index)] || card.proposal.default_reviewer || "")))
                            value: card.reviewers[phase.index] || ""
                            suggested: phase.sug.review_by
                            onPicked: v => card.reviewers = card.setAt(card.reviewers, phase.index, v)
                        }
                    }
                }
            }
        }

        // Change: what to tell the agent.
        ThemedTextArea {
            id: changeText
            objectName: "queueProposalChangeText"
            visible: card.changing
            width: parent.width
            implicitHeight: qv.px(64)
            radius: 8
            placeholderText: qsTr("What should change? (optional)")
        }
        Text {
            width: parent.width
            visible: card.message.length > 0
            text: card.message
            color: card.messageIsError ? qv.cDanger : qv.cSub
            wrapMode: Text.WordWrap
            font.pixelSize: qv.px(12)
        }
        Flow {
            width: parent.width
            spacing: qv.px(8)
            QueueButton {
                objectName: "queueProposalAdd"
                qv: card.qv
                primary: true
                enabled: !card.busy
                text: card.mode === "overnight" ? qsTr("Add and mark ready") : qsTr("Add to queue")
                onClicked: card.add()
            }
            QueueButton {
                objectName: "queueProposalChange"
                qv: card.qv
                enabled: card.paneOpen && !card.busy
                text: card.changing ? qsTr("Send to the agent") : qsTr("Change…")
                onClicked: card.changing ? card.sendChange() : (card.changing = true)
                ToolTip.visible: hovered && !card.paneOpen
                ToolTip.delay: 300
                ToolTip.text: qsTr("The agent's pane is closed: Add it as it is, or Discard it")
            }
            QueueButton {
                shown: card.changing
                qv: card.qv
                text: qsTr("Cancel")
                onClicked: card.changing = false
            }
            QueueButton {
                objectName: "queueProposalDiscard"
                qv: card.qv
                danger: true
                enabled: !card.busy
                text: qsTr("Discard")
                onClicked: card.discard()
            }
        }
    }
}
