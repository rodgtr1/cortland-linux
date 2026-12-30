import QtQuick
import QtQuick.Controls

// The queue's detail drawer (QueueView.qml), sliding in from the right: id
// and where, title and its current step, then what needs you, open (the
// worker's question with an answer box, a review's verdict with Accept and
// Send back, warnings, its PR's next step), then its steps in order
// (QueueTimeline.qml). Under them the long text, each a closed row
// (QueueFold.qml): the original request, what it's done when, and how the work
// was verified (its checks, the agent review's verdicts, the worker's evidence
// and report), with what needs a look always in view. Last its fixes (and
// theirs) each with its actions, its lead's answers, its worker,
// branch, base and after, and the actions for its state.
Rectangle {
    id: drawer
    objectName: "queueDrawer"
    property var queueView
    readonly property var v: queueView
    readonly property var it: v.sel || ({})
    readonly property var d: v.detail || ({})
    readonly property string state_: it.state || ""
    // Opened from Past runs: read only, its record and nothing that changes it.
    readonly property bool readOnly: v.pastSelected
    // The PR: its stack's (or its own, a loose item's).
    readonly property string prUrl: readOnly ? v.pastPrOf(it.id) : (it.pr_url || it.pr || "")
    // In review, and yours: not while the agent reviews it (until its verdict).
    readonly property bool deciding: !readOnly && state_ === "review" && !v.agentReviewing(it)
    // What a blocked item waits on: question, prompt, limit, sandbox or idle.
    readonly property string blockedKind: state_ === "blocked" ? (d.blocked_kind || it.blocked_kind || "question") : ""
    // A path in a "sandbox denied: …" line, to offer to allow.
    function deniedPath() {
        const m = /(\/[^\s:'"`)]+)/.exec(it.reason || "")
        return m ? m[1] : ""
    }
    property bool showOutput: false
    property bool confirmDrop: false
    // The agent reviews it: Decide without the reviewer, behind ⋯.
    readonly property bool agentReviewing: !readOnly && state_ === "review" && !deciding
    // Change lead…: while anything of it is left to lead.
    readonly property bool canChangeLead: !readOnly && state_ !== "" && state_ !== "done" && state_ !== "dropped"
    readonly property var leadTarget: ({ id: it.id || "", stack: it.stack || "", lead: it.lead || "" })
    // Its lead_pane (queue_show's), once the detail is this item's.
    readonly property var leadPane: (d.id === it.id && d.lead_pane) || null

    color: v.narrow ? appTheme.mantle : appTheme.mantle
    Rectangle { width: 1; height: parent.height; color: v.cLine; visible: !v.narrow }

    function focusFeedback() { Qt.callLater(() => { feedback.forceActiveFocus(); drawer.scrollToActions() }) }
    // The feedback box with its buttons under it, in view.
    function scrollToActions() {
        const top = feedback.mapToItem(col, 0, 0).y + col.y
        const bottom = actionsCol.mapToItem(col, 0, actionsCol.height).y + col.y + drawer.v.px(16)
        const y = Math.min(top - drawer.v.px(40), Math.max(flick.contentY, bottom - flick.height))
        flick.contentY = Math.max(0, Math.min(Math.max(0, flick.contentHeight - flick.height), y))
    }
    // The folded sections that are open, by name; closed again for another item.
    property var openSections: ({})
    function isOpen(name) { return !!openSections[name] }
    function toggle(name) { setOpen(name, !isOpen(name)) }
    function setOpen(name, on) {
        const o = Object.assign({}, openSections)
        o[name] = on
        openSections = o
    }
    // What it's doing, for how long in all; a finished one, what came of it.
    readonly property string headline: {
        const t = (d.id === it.id && d.timeline) || null
        const says = it.headline || it.status || ""  // a PR card's item has neither
        return t && t.headline && !it.step && (!says || says === "Done" || says === "Dropped") ? t.headline : says
    }
    // Focus the answer box and scroll it (and Send answer) into view, below
    // however long the question is.
    function focusAnswer() { Qt.callLater(() => { answer.forceActiveFocus(); drawer.scrollToAnswer() }) }
    // What verified it, open at `what` it links to: checks, review, evidence or
    // report (the review box's links, Check output).
    function scrollToVerified(what) {
        openSections = Object.assign({}, openSections, { verified: true, [what]: true })
        Qt.callLater(() => {
            const group = what === "checks" ? ranGroup : what === "review" ? reviewerGroup : workerGroup
            group.settle()
            verifiedFold.settle()
            drawer.scrollToFold(group)
        })
    }
    // One of its links: opens what it names under its line, or closes it.
    function toggleVerified(what) {
        if (what === "checks") showOutput = !isOpen("checks")
        toggle(what)
    }
    // A section just opened, at the top of the view.
    function scrollToFold(fold) {
        fold.settle()
        foldsCol.forceLayout()
        midCol.forceLayout()
        const top = fold.mapToItem(col, 0, 0).y + col.y - drawer.v.px(16)
        flick.contentY = Math.max(0, Math.min(Math.max(0, flick.contentHeight - flick.height), top))
    }
    readonly property var verification: v.verificationOf(it, d)
    // The verdict's text where it's in view (sent back, it fills the feedback
    // box instead), and the exceptions that doesn't say already.
    readonly property string verdictSays: state_ !== "review" || (it.verdict === "send_back" && !it.lead_asked) ? "" : v.verdictToAnswer(it, d)
    readonly property var exceptions: v.exceptionsOf(it, d, verdictSays)
    readonly property string checksWhy: deciding && v.checksUnclear(it) ? v.checksWhy(explain) : ""
    readonly property var opened: Object.keys(openSections).filter(k => openSections[k])
    readonly property var evidenceImages: v.evidenceImages(d)
    readonly property var evidenceFiles: v.evidenceFiles(d)
    function scrollToAnswer() {
        const top = answer.mapToItem(col, 0, 0).y + col.y
        const bottom = top + answer.height + drawer.v.px(56)
        if (bottom > flick.contentY + flick.height)
            flick.contentY = Math.min(Math.max(0, flick.contentHeight - flick.height), bottom - flick.height)
        else if (top < flick.contentY)
            flick.contentY = Math.max(0, top - drawer.v.px(16))
    }
    // The whole question arrives with the detail, after the tap: keep the
    // box in view if it has the focus.
    onDChanged: {
        if (answer.activeFocus) Qt.callLater(drawer.scrollToAnswer)
        prefill()
        Qt.callLater(syncBox)  // once what it reads (the question, the offers) is the new detail's
    }

    // Ask an agent (docs/queue.md, "Ask an agent"): its draft of your answer
    // to a question that's yours (queue_show's draft), asked for or in.
    // Stopped by a host its sandbox refused: no path to allow here, the
    // person's config.toml has the list.
    readonly property string deniedHost: blockedKind === "sandbox" ? (d.denied_host || "") : ""
    readonly property bool asksYou: !readOnly && blockedKind === "question" && !it.lead_asked
    readonly property var draft: (asksYou && d.id === it.id && d.draft) || null
    readonly property bool draftAsking: !!draft && draft.state === "asking"
    readonly property bool draftIn: !!draft && draft.state === "in"
    // The lead's escalation of this very question (queue_show's lead_advice):
    // {text, background?, reply?}. Never an earlier question's.
    readonly property var advice: (asksYou && d.id === it.id && d.lead_advice) || null
    property bool showBackground: false
    // Asked from here, until cortlandd says it's at work (or that it failed).
    property bool askingNow: false
    // Who drafted it, as the drawer names it.
    function draftByName(by) { return by === "lead" ? qsTr("the lead") : (by || qsTr("an agent")) }
    function capital(s) { return s.replace(/^./, c => c.toUpperCase()) }
    // The answers offered for this question, oldest first: the lead's
    // proposed reply, and each agent's draft.
    readonly property var offers: {
        const all = []
        if (advice && advice.reply) all.push({ key: "reply:" + (advice.at || ""), kind: "reply", by: "lead", text: advice.reply })
        const drafts = draft ? (draft.earlier || []).concat(draftIn ? [draft] : []) : []
        for (const x of drafts)
            if (x.text) all.push({ key: "draft:" + (x.at || ""), kind: "draft", by: x.by, text: x.text, why: x.why || "" })
        return all
    }
    // What the agents asked said is yours to decide, rather than draft it.
    readonly property var yoursNotes: draft ? (draft.earlier || []).concat(draftIn ? [draft] : []).filter(x => !x.text && x.yours) : []
    // Something to decide from: then the row is for editing and sending, and
    // another agent's opinion is behind its ⋯.
    readonly property bool advised: !!advice || offers.length > 0 || yoursNotes.length > 0
    readonly property bool busyAsking: draftAsking || askingNow

    // The answer box. What's in it may come from an offer, as you may have
    // edited it: Send records whose it was.
    property var boxFrom: null
    // The question the box is for, so a new one never inherits an offer.
    property string boxQuestion: ""
    // You typed in it (or emptied it): nothing goes in by itself any more.
    property bool boxTouched: false
    property bool boxSent: false
    // What you wrote for an earlier question, left for you to check.
    property bool boxStale: false
    // What an offer you asked for replaced, to put back.
    property var boxBefore: null
    property var boxFilled: ({})
    property bool boxWriting: false
    // Each item's box as you left it, for when you come back to it.
    property string boxItem: ""
    property var boxes: ({})
    readonly property string questionKey: {
        if (state_ !== "blocked" || d.id !== it.id) return ""
        if (blockedKind !== "question") return "kind:" + blockedKind
        return String(d.question_at || d.question || "")
    }
    function writeBox(text, from) {
        boxWriting = true
        answer.text = text
        boxWriting = false
        boxFrom = from
        boxStale = false
    }
    function offered(o) { return { key: o.key, kind: o.kind, by: o.by, text: o.text, why: o.why || "" } }
    function emptyBox() {
        writeBox("", null)
        boxTouched = false
        boxBefore = null
    }
    function keepBox() {
        if (!boxItem) return
        const all = Object.assign({}, boxes)
        all[boxItem] = { text: answer.text, from: boxFrom, question: boxQuestion, touched: boxTouched, sent: boxSent,
                         stale: boxStale, before: boxBefore, filled: boxFilled }
        boxes = all
    }
    function openBox(id) {
        const b = (id && boxes[id]) || {}
        writeBox(b.text || "", b.from || null)
        boxQuestion = b.question || ""
        boxTouched = !!b.touched
        boxSent = !!b.sent
        boxStale = !!b.stale
        boxBefore = b.before || null
        boxFilled = b.filled || {}
        boxItem = id
    }
    // The draft a card showed as you pressed its Answer: {item, question, key}.
    // It goes in the box rather than the first offer, once this item's detail
    // has it, but never over what you wrote or edited.
    property var wanted: null
    function answerFrom(id, question, key) {
        wanted = { item: id, question: question, key: key }
        focusAnswer()
        Qt.callLater(syncBox)
    }
    function takeWanted() {
        if (!wanted || wanted.item !== it.id) return
        if (wanted.question !== questionKey) { wanted = null; return }
        const o = offers.find(x => x.key === wanted.key)
        if (!o) return  // the card is ahead of this detail
        wanted = null
        const mine = answer.text.trim() && !(boxFrom && answer.text === boxFrom.text)
        if (!mine && !boxSent && !(boxFrom && boxFrom.key === o.key)) writeBox(o.text, offered(o))
    }
    // The item's detail came: a new question starts over (an offer you didn't
    // touch goes with its question; what you wrote stays, and says so), and
    // the first offer goes into a box you haven't touched, once.
    function syncBox() {
        if (readOnly || !questionKey) return
        if (boxQuestion !== questionKey) {
            if (boxQuestion) {
                if (!answer.text.trim() || (boxFrom && answer.text === boxFrom.text)) emptyBox()
                else { boxFrom = null; boxStale = true; boxBefore = null }
                showBackground = false
            }
            boxFilled = {}
            boxSent = false
            boxQuestion = questionKey
        }
        takeWanted()
        for (const o of offers) {
            if (boxFilled[o.key]) continue
            const filled = Object.assign({}, boxFilled)
            filled[o.key] = true
            boxFilled = filled
            if (!boxTouched && !boxSent && !answer.text.trim()) writeBox(o.text, offered(o))
        }
    }
    // You asked for it: what you had comes back with Undo.
    function useOffer(o) {
        const had = { text: answer.text, from: boxFrom, stale: boxStale }
        writeBox(o.text, offered(o))
        boxBefore = had.text.trim() ? had : null
        boxTouched = true
        Qt.callLater(() => { answer.forceActiveFocus(); drawer.scrollToAnswer() })
    }
    function undoOffer() {
        const had = boxBefore
        writeBox(had.text, had.from)
        boxStale = had.stale
        boxBefore = null
    }
    // `another`: a second opinion, from an agent that isn't the lead.
    function askAgent(another) {
        const id = it.id
        // Asked with nothing written: its draft may go into the box.
        if (!answer.text.trim()) boxTouched = false
        askingNow = true
        const request = another ? { another: true } : {}
        v.act("queue_ask_agent", id, request, (res) => {
            v.say(qsTr("Asked %1 to draft an answer.").arg(draftByName(res.asked)), false)
            if (v.selected !== id) return
            askingNow = false
            v.loadDetail()
        }, (err) => {
            if (v.selected === id) askingNow = false
            v.say(err || qsTr("That didn't work."), true)
        })
    }

    Connections {
        target: drawer.v
        function onSelectedChanged() {
            drawer.newBox("")
            drawer.prefill()
            drawer.wanted = null
            drawer.keepBox()
            drawer.openBox(drawer.v.selected)
            drawer.askingNow = false
            drawer.showBackground = false
            overruleText.text = ""
            drawer.overruling = false
            allowPath.text = ""
            drawer.showOutput = false
            drawer.openSections = ({})
            timelineView.opened = ({})
            drawer.confirmDrop = false
            drawer.dropLapsed = false
            dropTimer.stop()
            flick.contentY = 0
        }
    }
    // Drop's first tap arms it for 5 s; left alone, it says "Not dropped"
    // for a moment before it reads Drop again, so the reset is seen.
    Timer { id: dropTimer; objectName: "queueDrawerDropTimer"; interval: 5000
        onTriggered: { drawer.confirmDrop = false; drawer.dropLapsed = true; dropLapsedTimer.restart() } }
    property bool dropLapsed: false
    Timer { id: dropLapsedTimer; interval: 1500; onTriggered: drawer.dropLapsed = false }
    // As the review box: the reviewer's feedback fills Send back, once per review.
    property string prefilledFor: ""
    property string filled: ""      // the reviewer's feedback, as it was put in the box
    property bool fromLead: false   // the box has what the lead proposes
    // The review the box is for. What's in it, filled in or yours, ends with
    // that review: with the next round, or once the item leaves review (sent
    // back from the card's box or the drawer, the other one still has it).
    property string boxFor: ""
    function newBox(key) {
        feedback.text = ""
        prefilledFor = ""
        filled = ""
        fromLead = false
        boxFor = key
    }
    function prefill() {
        const key = (it.id || "") + ":" + (it.review_round || 0)
        const review = state_ === "review" ? key : ""
        if (it.id && boxFor !== review) newBox(review)
        if (!v.detailIsCurrent(it, d)) return
        // Feedback a Send back couldn't deliver (no worker, none resumed):
        // kept on the item, and filled in to try again with.
        if (state_ === "review" && d.id === it.id && d.unsent_feedback && prefilledFor !== key + ":unsent") {
            prefilledFor = key + ":unsent"
            if (!feedback.text.trim()) { feedback.text = d.unsent_feedback; fromLead = false }
            return
        }
        // The feedback its lead proposes, over the reviewer's if you haven't touched that.
        const lead = v.leadAdvice(it, d)
        if (lead && lead.reply && prefilledFor !== key + ":unsent") {
            if (prefilledFor === key + ":lead") return
            prefilledFor = key + ":lead"
            if (!feedback.text.trim() || feedback.text === filled) {
                feedback.text = lead.reply
                fromLead = true
            }
            return
        }
        // With the item's detail: its reviews hold the whole feedback.
        if (state_ !== "review" || it.verdict !== "send_back" || prefilledFor === key || prefilledFor === key + ":unsent" || d.id !== it.id) return
        const text = v.verdictText(it, d)
        if (!text) return
        prefilledFor = key
        if (!feedback.text.trim()) { feedback.text = text; filled = feedback.text; fromLead = false }
    }
    onItChanged: prefill()
    readonly property var reviews: d.reviews || []
    // The lead's answers to the worker's questions, its escalations, and your
    // overrules (queue_show's answers), oldest first; the last lead answer can
    // be overruled.
    // (The escalation you're answering now isn't one: it's above the box.)
    readonly property var answers: (d.answers || []).filter(a => a.kind !== "fallback"
        && !(advice && a.kind === "escalate" && a.at === advice.at))
    readonly property int lastLeadAnswer: {
        for (let i = answers.length - 1; i >= 0; --i)
            if (answers[i].kind === "answer" && answers[i].by !== "you") return i
        return -1
    }
    // Your own answers are logged when an agent drafted them.
    readonly property bool anyYours: answers.some(a => a.kind === "answer" && a.by === "you")
    property bool overruling: false

    function afterOf() {
        const ids = it.after || []
        if (ids.length === 0) return qsTr("nothing")
        const names = ids.map(id => { const x = v.itemById(id); return x ? v.titleOf(x) : id }).join(", ")
        return it.after_mode === "merged" ? qsTr("%1 (once merged)").arg(names) : names
    }
    function baseText() {
        if (it.base) return it.base
        if (state_ === "draft" || state_ === "ready") return qsTr("decided at start")
        return "—"
    }
    // What hangs under it: its fixes and theirs.
    readonly property var fixes: v.fixesOf(it)
    // Its worktree is there with work in it.
    function hasDiff(item) {
        return !!item.worktree && ["running", "checking", "review", "blocked", "stale"].indexOf(item.state || "") >= 0
    }
    readonly property var checks: d.checks_results || []
    // Why its checks came to what they did (queueexplain.h): the drawer's
    // own fetch (queue_show) when it's this item's, else the list's.
    readonly property var explain: (d.id === it.id && d.checks_explain) || it.checks_explain || null

    // Change lead… (docs/queue.md, "Change the lead"), in the ⋯ menus.
    component ChangeLeadItem: MenuItem {
        id: changeLeadItem
        text: qsTr("Change lead\u2026")
        implicitHeight: drawer.v.px(32)
        contentItem: Text {
            leftPadding: drawer.v.px(4)
            text: changeLeadItem.text
            color: drawer.v.cText
            font.pixelSize: drawer.v.px(13)
            verticalAlignment: Text.AlignVCenter
        }
        background: Rectangle {
            color: changeLeadItem.highlighted ? drawer.v.cLine : "transparent"
            radius: Math.min(4, appTheme.radius)
        }
        ToolTip.visible: hovered
        ToolTip.delay: 600
        ToolTip.text: drawer.it.stack ? qsTr("Hand its stack's questions to another agent's pane, or to you")
                                      : qsTr("Hand its questions to another agent's pane, or to you")
        onTriggered: drawer.v.changeLead(drawer.leadTarget, reviewMore)
    }
    component Heading: Text {
        color: drawer.v.cSub
        font.pixelSize: drawer.v.px(12)
        font.weight: Font.DemiBold
        font.letterSpacing: drawer.v.px(12) * 0.08
        font.capitalization: Font.AllUppercase
    }
    // A spec or report, rendered; its links open in the browser or the
    // editor (relative to the repository, then to the spec's folder).
    component Markdown: QueueMarkdown {
        qv: drawer.v
        directories: [drawer.v.model.root, drawer.specDirectory()]
        onOpenUrl: (url) => Qt.openUrlExternally(url)
        onOpenFile: (path) => drawer.v.openFile(path)
        onUnresolved: (link) => drawer.v.say(qsTr("Can't open %1: no such file.").arg(link), true)
    }
    function specDirectory() {
        const f = drawer.d.file || drawer.it.file || ""
        const i = f.lastIndexOf("/")
        return i > 0 ? f.slice(0, i) : ""
    }
    component Field: Row {
        property string label
        property string value
        property bool mono: true
        width: parent.width
        spacing: drawer.v.px(12)
        Text {
            width: drawer.v.px(72)
            text: parent.label
            color: drawer.v.cSub
            font.pixelSize: drawer.v.px(13)
        }
        Text {
            width: parent.width - drawer.v.px(84)
            text: parent.value
            color: drawer.v.cText
            wrapMode: parent.mono ? Text.WrapAnywhere : Text.Wrap  // prose at its words
            font.family: parent.mono ? drawer.v.mono : Qt.application.font.family
            font.pixelSize: drawer.v.px(parent.mono ? 12 : 13)
        }
    }

    // Pinned top bar: always visible while scrolling so Close (X) and Edit spec
    // never scroll out of reach in long specs or narrow sidebars.
    Rectangle {
        id: topBar
        objectName: "queueDrawerTopBar"
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.leftMargin: 1
        anchors.right: parent.right
        height: drawer.v.px(44)
        color: drawer.color
        z: 2
        MouseArea {
            anchors.fill: parent
            onPressed: (mouse) => { drawer.v.press(true); mouse.accepted = true }
            onReleased: drawer.v.press(false)
            onCanceled: drawer.v.press(false)
        }
        Text {
            anchors.left: parent.left
            anchors.leftMargin: drawer.v.px(drawer.v.narrow ? 16 : 26)
            anchors.right: topBarActions.left
            anchors.rightMargin: drawer.v.px(8)
            anchors.verticalCenter: parent.verticalCenter
            elide: Text.ElideRight
            text: drawer.v.placeOf(drawer.it)
            color: drawer.v.cSub
            font.family: drawer.v.mono
            font.pixelSize: drawer.v.px(12)
        }
        Row {
            id: topBarActions
            anchors.right: parent.right
            anchors.rightMargin: drawer.v.px(drawer.v.narrow ? 10 : 18)
            anchors.verticalCenter: parent.verticalCenter
            spacing: drawer.v.px(6)
            QueueButton {
                objectName: "queueDrawerTopEditSpec"
                qv: drawer.v
                shown: !drawer.readOnly && (drawer.state_ === "draft" || drawer.state_ === "ready")
                text: qsTr("Edit spec")
                onClicked: drawer.v.openFile(drawer.it.file)
            }
            Rectangle {
                id: close
                objectName: "queueDrawerClose"
                anchors.verticalCenter: parent.verticalCenter
                width: 34; height: 34; radius: 17
                color: closeHover.hovered ? drawer.v.cLine : "transparent"
                VectorIcon {
                    anchors.centerIn: parent
                    width: 16; height: 16
                    svg: '<path d="M6 6l12 12M18 6L6 18"/>'
                    color: drawer.v.cSub
                    strokeWidth: 2.2
                }
                HoverHandler { id: closeHover; cursorShape: Qt.PointingHandCursor }
                TapHandler {  // as QueueView's Tap
                    gesturePolicy: TapHandler.ReleaseWithinBounds
                    onPressedChanged: drawer.v.press(pressed)
                    onTapped: drawer.v.closeDrawer()
                }
            }
        }
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 1
            color: drawer.v.cLine
        }
    }

    Flickable {
        id: flick
        anchors.top: topBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: 1
        contentWidth: width
        contentHeight: Math.max(height, col.implicitHeight + 2 * col.y)
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        // Under the content, the whole drawer: over the panel (narrow, the
        // drawer covers it) a tap on it stops here, so nothing under it (+ Add
        // under the X, a track line) also acts, and the pane becomes active.
        MouseArea {
            width: flick.contentWidth
            height: flick.contentHeight
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
            onPressed: drawer.v.activated()
        }

        // In order: what needs you (with the actions, for a review to decide,
        // and its PR's next step), its steps and the long text, its PR when
        // there's nothing to do there, its fields, and the other actions.
        Item {
            id: col
            x: drawer.v.px(drawer.v.narrow ? 16 : 28)
            y: drawer.v.px(drawer.v.narrow ? 16 : 28)
            width: flick.width - 2 * x
            readonly property real spacing: drawer.v.px(22)
            // Placed by hand: an item that moves from one Column to another
            // may not be drawn, or take taps, where it went.
            readonly property bool prFirst: integrationCol.yours
            readonly property real decideAt: headCol.height + drawer.v.px(drawer.deciding ? 10 : 22)
            readonly property real prAt: drawer.deciding ? decideAt + room(actionsCol) : decideAt
            readonly property real stepsAt: prAt + (prFirst ? room(integrationCol) : 0)
            readonly property real afterSteps: stepsAt + room(midCol)
            readonly property real tailAt: afterSteps + (prFirst ? 0 : room(integrationCol))
            readonly property real endAt: tailAt + room(tailCol)
            // Not `visible`: false for all of it while the drawer fades in.
            function room(part) { return part.height > 0 && (part !== integrationCol || !!integrationCol.integ) ? part.height + spacing : 0 }
            implicitHeight: endAt + (drawer.deciding ? 0 : room(actionsCol)) - spacing
            height: implicitHeight

            Column {
                id: headCol
                width: parent.width
                spacing: col.spacing

                // title and status (id · where and Close live in the pinned topBar above).
                Column {
                    id: titleCol
                    width: parent.width
                    spacing: drawer.v.px(6)
                    Text {
                        width: parent.width
                        text: drawer.v.titleOf(drawer.it)
                        textFormat: Text.PlainText
                        color: drawer.v.cText
                        wrapMode: Text.WordWrap
                        font.pixelSize: drawer.v.px(19)
                        font.weight: Font.DemiBold
                    }
                    Row {
                        spacing: drawer.v.px(7)
                        width: parent.width
                        Rectangle {
                            anchors.verticalCenter: parent.verticalCenter
                            width: drawer.v.px(7); height: width; radius: width / 2
                            color: drawer.v.tone(drawer.it.role)
                        }
                        Text {
                            width: parent.width - drawer.v.px(14)
                            objectName: "queueDrawerHeadline"
                            text: drawer.headline
                            color: drawer.v.tone(drawer.it.role)
                            wrapMode: Text.WordWrap
                            font.pixelSize: drawer.v.px(13)
                        }
                    }
                    // "Recovered once": why the time above is shorter than
                    // the work (docs/queue.md, "Resume").
                    Text {
                        objectName: "queueDrawerRecovered"
                        readonly property int count: drawer.it.auto_resumes || 0
                        width: parent.width
                        visible: drawer.state_ === "running" && count > 0
                        text: (count === 1 ? qsTr("The worker's session ended, and Cortland resumed its conversation once.")
                                           : qsTr("The worker's session ended, and Cortland resumed its conversation %1 times.").arg(count))
                              + " " + qsTr("The timer measures the current run only.")
                        color: drawer.v.cSub
                        wrapMode: Text.WordWrap
                        font.pixelSize: drawer.v.px(12)
                    }
                }

                // A past run's record: nothing here changes it.
                Text {
                    objectName: "queueDrawerReadOnly"
                    visible: drawer.readOnly
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: qsTr("Past run: read only. Its branch and worktree are left as they were.")
                    color: drawer.v.cSub
                    font.pixelSize: drawer.v.px(12)
                }

                // Ready while the runner is paused: it won't start until it runs.
                // (Here too, since in the sidebar the drawer covers the header.)
                Row {
                    objectName: "queueDrawerStart"
                    visible: !drawer.readOnly && drawer.state_ === "ready" && !drawer.v.runnerOn
                    width: parent.width
                    spacing: drawer.v.px(10)
                    Text {
                        width: parent.width - drawerStart.width - parent.spacing
                        anchors.verticalCenter: parent.verticalCenter
                        wrapMode: Text.WordWrap
                        text: qsTr("Waiting for the runner: it's paused, so this won't start.")
                        color: drawer.v.cSub
                        font.pixelSize: drawer.v.px(13)
                    }
                    QueueButton {
                        id: drawerStart
                        qv: drawer.v
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Start runner")
                        primary: true
                        fill: drawer.v.cRunning
                        onClicked: drawer.v.toggleRunner()
                    }
                }

                // Cortland's message to an agent's pane that it couldn't confirm
                // was sent (it may sit in that pane's input box, beside whatever
                // the person types there), or that waits on the person: which
                // message, which pane, a way there, and a way to say it's dealt with.
                // Held (never typed) and unconfirmed (typed, not seen taken) are
                // told apart: what an empty box means, and what saying so does,
                // differ.
                Rectangle {
                    id: unsentBox
                    objectName: "queueUnsent"
                    visible: !drawer.readOnly && !!drawer.it.unsent
                    width: parent.width
                    height: visible ? unsentCol.implicitHeight + 2 * unsentCol.y : 0
                    radius: 12
                    color: drawer.v.cLine
                    readonly property bool waiting: drawer.it.unsent_stage ? drawer.it.unsent_stage === "held"
                                                                           : String(drawer.it.unsent_note || "").startsWith("Waiting")
                    // What cortlandd knew of the box when you last looked: as this
                    // opened, or Go to pane. It refuses "empty" for text since.
                    property string seen: ""
                    readonly property string subject: visible ? drawer.it.id + " " + drawer.it.unsent_pane : ""
                    onSubjectChanged: look()
                    function look() {
                        const of = subject
                        seen = ""
                        if (!of) return
                        drawer.v.ask("queue_unsent_clear", drawer.it.id, { look: true }, res => {
                            if (of === unsentBox.subject) unsentBox.seen = String((res && res.seen) || "")
                        })
                    }
                    Column {
                        id: unsentCol
                        x: drawer.v.px(16); y: drawer.v.px(14)
                        width: parent.width - 2 * x
                        spacing: drawer.v.px(10)
                        Text {
                            objectName: "queueUnsentHeading"
                            text: unsentBox.waiting ? qsTr("Cortland hasn't typed its message yet")
                                                    : qsTr("Cortland's message may be unsent")
                            color: drawer.v.cBlocked
                            font.pixelSize: drawer.v.px(12)
                            font.weight: Font.DemiBold
                        }
                        Text {
                            objectName: "queueUnsentNote"
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: drawer.it.unsent_note || ""
                            color: drawer.v.cText
                            font.pixelSize: drawer.v.px(13)
                        }
                        Text {
                            objectName: "queueUnsentHelp"
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: unsentBox.waiting
                                  ? qsTr("The message isn't in the pane. Cortland goes by the keys pressed there, not by what the box shows, so the box can look empty while Cortland still counts text in it. If there's text, send or clear it. If it's empty, say so: Cortland then types the message, once, when the agent is at its prompt.")
                                  : qsTr("The box may look empty: the agent may have taken the message late, or someone cleared it. Check the agent's conversation for it. Cortland never types it again, so if it didn't arrive, send it yourself. Saying the box is empty only clears this note and lets later messages through.")
                            color: drawer.v.cSub
                            font.pixelSize: drawer.v.px(12)
                        }
                        Row {
                            spacing: drawer.v.px(10)
                            QueueButton {
                                objectName: "queueUnsentGoToPane"
                                qv: drawer.v
                                text: qsTr("Go to pane")
                                primary: true
                                fill: drawer.v.cBlocked
                                onClicked: {
                                    unsentBox.look()
                                    drawer.v.goToPane(drawer.it.unsent_pane)
                                }
                            }
                            QueueButton {
                                objectName: "queueUnsentClear"
                                qv: drawer.v
                                text: qsTr("Its input box is empty")
                                onClicked: drawer.v.act("queue_unsent_clear", drawer.it.id, { seen: unsentBox.seen }, () => {},
                                                        err => {
                                                            drawer.v.say(err || qsTr("That didn't work."), true)
                                                            unsentBox.look()
                                                        })
                            }
                        }
                    }
                }

                // Blocked: what it waits on. A question gets an answer box; a
                // prompt in the pane can only be answered there (the box can't
                // pick a menu option), so it shows the pane's text and Go to pane;
                // a sandbox denial offers to allow a path or re-run unsandboxed.
                Rectangle {
                    visible: drawer.state_ === "blocked"
                    width: parent.width
                    height: askCol.implicitHeight + 2 * askCol.y
                    radius: 12
                    color: drawer.v.cLine
                    Column {
                        id: askCol
                        x: drawer.v.px(16); y: drawer.v.px(14)
                        width: parent.width - 2 * x
                        spacing: drawer.v.px(10)
                        Text {
                            objectName: "queueBlockedHeading"
                            text: drawer.blockedKind === "prompt" ? qsTr("The worker waits at a prompt in its pane")
                                  : drawer.blockedKind === "limit" ? qsTr("The worker hit a usage limit")
                                  : drawer.deniedHost ? qsTr("The sandbox refused a host the worker needs")
                                  : drawer.blockedKind === "sandbox" ? qsTr("The sandbox denied something")
                                  : drawer.blockedKind === "api_error" ? qsTr("The worker hit an API error")
                                  : drawer.blockedKind === "login" ? qsTr("The worker isn't logged in")
                                  : drawer.blockedKind === "idle" ? qsTr("The worker went idle without reporting")
                                  : drawer.it.lead_asked && !drawer.it.lead_delivered ? qsTr("The worker asks · on its way to the lead")
                                  : drawer.it.lead_asked ? qsTr("The worker asks · asked the lead")
                                                         : qsTr("The worker asks")
                            color: drawer.v.cBlocked
                            font.pixelSize: drawer.v.px(12)
                            font.weight: Font.DemiBold
                        }
                        // Why the question is yours and not the lead's: its
                        // escalation note, or why it wasn't asked or didn't answer.
                        Text {
                            objectName: "queueLeadNote"
                            visible: (drawer.it.lead_note || "").length > 0 && !drawer.advice
                            width: parent.width
                            text: drawer.it.lead_note || ""
                            color: drawer.v.cSub
                            wrapMode: Text.WordWrap
                            font.pixelSize: drawer.v.px(12)
                            font.italic: true
                        }
                        Text {
                            visible: !!drawer.it.lead_asked
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: drawer.it.lead_delivered
                                  ? qsTr("The stack's lead (the agent that planned it) has the question: it answers what the plan settles and hands you the rest. You can answer first.")
                                  : qsTr("The question goes to the stack's lead (the agent that planned it) once it's at its prompt with an empty input box; Cortland never types it over your text there. If it can't, the question comes to you. You can answer first.")
                            color: drawer.v.cSub
                            font.pixelSize: drawer.v.px(12)
                        }
                        // A question (or a denial the worker asked about): the
                        // whole of it, rendered (queue_show's question; the reason
                        // is cut short). The drawer scrolls; the answer box follows.
                        Markdown {
                            objectName: "queueQuestion"
                            visible: drawer.blockedKind === "question" || drawer.blockedKind === "sandbox"
                            height: visible ? implicitHeight : 0
                            text: (drawer.d.question || drawer.it.reason || "").trim()
                            color: drawer.v.cText
                            pixelSize: drawer.v.px(14)
                        }
                        // The lead's advice on this question, whole, and that it's
                        // still yours: escalating isn't answering.
                        Column {
                            objectName: "queueLeadAdvice"
                            visible: !!drawer.advice
                            width: parent.width
                            spacing: drawer.v.px(6)
                            Rectangle { width: parent.width; height: 1; color: drawer.v.cBorder }
                            Text {
                                width: parent.width
                                topPadding: drawer.v.px(4)
                                text: qsTr("The lead's advice")
                                color: drawer.v.cBlocked
                                font.pixelSize: drawer.v.px(12)
                                font.weight: Font.DemiBold
                            }
                            Markdown {
                                objectName: "queueLeadAdviceText"
                                text: drawer.advice ? drawer.advice.text : ""
                                color: drawer.v.cText
                                pixelSize: drawer.v.px(14)
                            }
                            Item {
                                objectName: "queueLeadBackgroundToggle"
                                signal clicked()
                                onClicked: drawer.showBackground = !drawer.showBackground
                                visible: !!drawer.advice && !!drawer.advice.background
                                width: backgroundToggle.implicitWidth
                                height: drawer.v.px(24)
                                Text {
                                    id: backgroundToggle
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: drawer.showBackground ? qsTr("\u25be Hide the background") : qsTr("\u25b8 Show the background")
                                    color: drawer.v.cSub
                                    font.pixelSize: drawer.v.px(12)
                                }
                                HoverHandler { cursorShape: Qt.PointingHandCursor }
                                TapHandler {  // as QueueView's Tap
                                    gesturePolicy: TapHandler.ReleaseWithinBounds
                                    onPressedChanged: drawer.v.press(pressed)
                                    onTapped: parent.clicked()
                                }
                            }
                            Markdown {
                                objectName: "queueLeadBackground"
                                visible: drawer.showBackground && !!drawer.advice && !!drawer.advice.background
                                height: visible ? implicitHeight : 0
                                text: (drawer.advice && drawer.advice.background) || ""
                                color: drawer.v.cSub
                                pixelSize: drawer.v.px(13)
                            }
                            Text {
                                width: parent.width
                                wrapMode: Text.WordWrap
                                text: qsTr("The decision is yours. The worker hasn't been told any of this: it gets only what you send.")
                                color: drawer.v.cSub
                                font.pixelSize: drawer.v.px(12)
                            }
                        }
                        Text {
                            visible: drawer.blockedKind === "prompt" || drawer.blockedKind === "limit"
                                     || drawer.blockedKind === "api_error" || drawer.blockedKind === "login"
                                     || drawer.blockedKind === "idle"
                            width: parent.width
                            text: drawer.it.reason || ""
                            color: drawer.v.cText
                            wrapMode: Text.WordWrap
                            lineHeight: 1.2
                            font.pixelSize: drawer.v.px(14)
                        }
                        // What the pane shows now.
                        Rectangle {
                            visible: drawer.blockedKind !== "question" && (drawer.d.screen || "").trim().length > 0
                            width: parent.width
                            height: visible ? screenText.implicitHeight + 16 : 0
                            radius: 8
                            color: appTheme.background
                            TextEdit {
                                id: screenText
                                objectName: "queuePromptText"
                                x: 8; y: 8
                                width: parent.width - 16
                                readOnly: true
                                selectByMouse: true
                                wrapMode: TextEdit.WrapAnywhere
                                text: (drawer.d.screen || "").trim()
                                color: drawer.v.cSub
                                font.family: drawer.v.mono
                                font.pixelSize: drawer.v.px(11)
                            }
                        }
                        Text {
                            visible: drawer.blockedKind === "prompt"
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: qsTr("Answer it in the worker's pane: an approval or a menu takes a key there.")
                            color: drawer.v.cSub
                            font.pixelSize: drawer.v.px(12)
                        }
                        // Idle: its turn ended twice without a report, once after
                        // Cortland's reminder. Look in its pane, or message it.
                        Text {
                            visible: drawer.blockedKind === "idle"
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: qsTr("Its turn ended without a report, and again after a reminder. Look in its pane (a background command may be stuck), or tell it what to do; once it works again the item runs on.")
                            color: drawer.v.cSub
                            font.pixelSize: drawer.v.px(12)
                        }
                        QueueButton {
                            objectName: "queueGoToPane"
                            visible: drawer.blockedKind === "prompt" || drawer.blockedKind === "api_error" || drawer.blockedKind === "login"
                                     || drawer.blockedKind === "idle"
                            qv: drawer.v
                            text: qsTr("Go to pane")
                            primary: drawer.blockedKind !== "api_error"  // answering it is
                            fill: drawer.v.cBlocked
                            onClicked: {
                                if (!drawer.it.pane) { drawer.v.say(drawer.it.resumable ? qsTr("The worker's pane is gone: resume or retry it instead.") : qsTr("The worker's pane is gone: retry instead."), true); return }
                                drawer.v.goToPane(drawer.it.pane)
                            }
                        }
                        // What its sandbox refused, whatever it's blocked on: it
                        // may be why. Allowing one is a line in config.toml.
                        RefusedHosts {
                            objectName: "queueRefusedHosts"
                            visible: hosts.length > 0
                            width: parent.width
                            hosts: drawer.d.refused_hosts || []
                            dropped: drawer.d.refused_dropped || 0
                            textColor: drawer.v.cText
                            subColor: drawer.v.cSub
                            pixelSize: drawer.v.px(12)
                        }
                        Column {
                            visible: drawer.deniedHost.length > 0
                            width: parent.width
                            spacing: drawer.v.px(8)
                            Text {
                                width: parent.width
                                wrapMode: Text.WordWrap
                                text: qsTr("Once config.toml allows it, run the item again: a running worker keeps the list it started with. Or tell the worker below how to do without it.")
                                color: drawer.v.cSub
                                font.pixelSize: drawer.v.px(12)
                            }
                            Flow {
                                width: parent.width
                                spacing: drawer.v.px(8)
                                QueueButton {
                                    objectName: "queueRunAgain"
                                    qv: drawer.v
                                    text: qsTr("Run again")
                                    primary: true
                                    fill: drawer.v.cBlocked
                                    onClicked: drawer.v.act("queue_retry", drawer.it.id)
                                }
                                QueueButton {
                                    qv: drawer.v
                                    text: qsTr("Re-run unsandboxed")
                                    onClicked: drawer.v.act("queue_retry", drawer.it.id, { unsandboxed: true })
                                }
                            }
                        }
                        // A sandbox denial: allow a path for this item, or run it unsandboxed.
                        Column {
                            objectName: "queueAllowBox"
                            visible: drawer.blockedKind === "sandbox" && !drawer.deniedHost
                            width: parent.width
                            spacing: drawer.v.px(8)
                            Text {
                                width: parent.width
                                wrapMode: Text.WordWrap
                                text: qsTr("Allow a folder for this item (it runs again with it writable), or run it again unsandboxed.")
                                color: drawer.v.cSub
                                font.pixelSize: drawer.v.px(12)
                            }
                            ThemedTextField {
                                id: allowPath
                                objectName: "queueAllowPath"
                                width: parent.width
                                placeholderText: drawer.deniedPath() || qsTr("/path/to/allow")
                            }
                            Flow {
                                width: parent.width
                                spacing: drawer.v.px(8)
                                QueueButton {
                                    qv: drawer.v
                                    text: qsTr("Allow and re-run")
                                    primary: true
                                    fill: drawer.v.cBlocked
                                    onClicked: {
                                        const path = allowPath.text.trim() || drawer.deniedPath()
                                        if (!path) { allowPath.forceActiveFocus(); return }
                                        drawer.v.act("queue_allow", drawer.it.id, { path: path })
                                    }
                                }
                                QueueButton {
                                    qv: drawer.v
                                    text: qsTr("Re-run unsandboxed")
                                    onClicked: drawer.v.act("queue_retry", drawer.it.id, { unsandboxed: true })
                                }
                            }
                        }
                        Repeater {
                            model: drawer.yoursNotes
                            delegate: Text {
                                required property var modelData
                                objectName: "queueDraftYours"
                                width: parent.width
                                wrapMode: Text.WordWrap
                                textFormat: Text.PlainText
                                text: qsTr("%1 says it's yours to decide: %2")
                                          .arg(drawer.capital(drawer.draftByName(modelData.by))).arg(modelData.yours)
                                color: drawer.v.cText
                                font.pixelSize: drawer.v.px(13)
                            }
                        }
                        // Offered, and not what's in the box (you were writing, or
                        // another is there): to read, and to swap in.
                        Repeater {
                            model: drawer.offers.filter(o => !drawer.boxFrom || drawer.boxFrom.key !== o.key)
                            delegate: Column {
                                id: offer
                                required property var modelData
                                objectName: "queueOffer"
                                width: parent.width
                                spacing: drawer.v.px(4)
                                Text {
                                    width: parent.width
                                    text: offer.modelData.kind === "reply"
                                          ? qsTr("The lead's proposed reply")
                                          : qsTr("Draft by %1").arg(drawer.draftByName(offer.modelData.by))
                                    color: drawer.v.cSub
                                    font.pixelSize: drawer.v.px(12)
                                    font.weight: Font.DemiBold
                                }
                                Text {
                                    objectName: "queueOfferText"
                                    width: parent.width
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    text: offer.modelData.text
                                    color: drawer.v.cText
                                    font.pixelSize: drawer.v.px(13)
                                }
                                Text {
                                    visible: !!offer.modelData.why
                                    width: parent.width
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    text: qsTr("Why: %1").arg(offer.modelData.why || "")
                                    color: drawer.v.cSub
                                    font.pixelSize: drawer.v.px(12)
                                    font.italic: true
                                }
                                QueueButton {
                                    objectName: "queueUseDraft"
                                    qv: drawer.v
                                    size: 28
                                    text: offer.modelData.kind === "reply" ? qsTr("Use this reply") : qsTr("Use this draft")
                                    onClicked: drawer.useOffer(offer.modelData)
                                }
                            }
                        }
                        Text {
                            objectName: "queueAnswerLabel"
                            visible: drawer.blockedKind !== "prompt"
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: drawer.boxStale ? qsTr("You wrote this before the worker's latest question: check it before you send")
                                  : drawer.blockedKind === "limit" ? qsTr("Once the limit resets, tell it to go on")
                                  : drawer.blockedKind === "api_error" ? qsTr("Answer it to try again")
                                  : drawer.blockedKind === "login" ? qsTr("Once you've logged in, tell it to go on")
                                  : drawer.blockedKind === "idle" ? qsTr("Or tell the worker")
                                  : !drawer.boxFrom ? qsTr("Your answer")
                                  : drawer.boxFrom.kind === "reply" ? qsTr("Proposed by the lead, not sent: edit it, then send")
                                  : drawer.boxFrom.kind === "advice" ? qsTr("From the lead's advice, not sent: edit it into your answer, then send")
                                  : qsTr("Drafted by %1: edit it, then send").arg(drawer.draftByName(drawer.boxFrom.by))
                            color: drawer.boxFrom || drawer.boxStale ? drawer.v.cBlocked : drawer.v.cSub
                            font.pixelSize: drawer.v.px(12)
                            font.weight: drawer.boxFrom || drawer.boxStale ? Font.DemiBold : Font.Normal
                        }
                        ThemedTextArea {
                            id: answer
                            objectName: "queueAnswer"
                            visible: drawer.blockedKind !== "prompt"
                            width: parent.width
                            // Room to read and edit what's in it, to a point: then it scrolls.
                            implicitHeight: Math.max(drawer.v.px(64), Math.min(drawer.v.px(220), textArea.contentHeight + 22))
                            radius: 8
                            placeholderText: drawer.blockedKind === "limit" || drawer.blockedKind === "api_error" || drawer.blockedKind === "login"
                                             ? qsTr("Go on where you left off.")
                                             : drawer.blockedKind === "idle" ? qsTr("Stop what's stuck, then report.")
                                                                            : qsTr("Type the answer the worker gets…")
                        }
                        // Emptied: what you write next is yours, not the offer's.
                        Connections {
                            target: answer.textArea
                            function onTextChanged() {
                                if (drawer.boxWriting) return
                                drawer.boxTouched = true
                                drawer.wanted = null
                                if (!answer.text.trim()) { drawer.boxFrom = null; drawer.boxStale = false }
                            }
                        }
                        // The draft's reasoning, below the box; or that it's being drafted.
                        Text {
                            objectName: "queueDraftWhy"
                            visible: drawer.blockedKind === "question" && !!drawer.boxFrom && !!drawer.boxFrom.why
                            width: parent.width
                            wrapMode: Text.WordWrap
                            textFormat: Text.PlainText
                            text: qsTr("Why: %1").arg((drawer.boxFrom && drawer.boxFrom.why) || "")
                            color: drawer.v.cSub
                            font.pixelSize: drawer.v.px(12)
                            font.italic: true
                        }
                        Text {
                            objectName: "queueDraftAsking"
                            visible: drawer.askingNow || (!!drawer.draft && drawer.draft.state !== "in")
                            width: parent.width
                            wrapMode: Text.WordWrap
                            text: drawer.draftAsking ? qsTr("Asked %1 to draft an answer: it's working on it, and its draft shows here.")
                                                           .arg(drawer.draftByName(drawer.draft.by))
                                  : drawer.askingNow ? qsTr("Asking for a draft\u2026")
                                  : drawer.draft ? qsTr("%1's pane closed before it drafted an answer.")
                                                       .arg(drawer.capital(drawer.draftByName(drawer.draft.by)))
                                                 : ""
                            color: drawer.v.cSub
                            font.pixelSize: drawer.v.px(12)
                        }
                        Flow {
                            visible: drawer.blockedKind !== "prompt"
                            width: parent.width
                            spacing: drawer.v.px(8)
                            QueueButton {
                                objectName: "queueSendAnswer"
                                qv: drawer.v
                                text: qsTr("Send answer")
                                primary: drawer.blockedKind !== "sandbox" && drawer.blockedKind !== "idle" && drawer.blockedKind !== "login"
                                fill: drawer.v.cBlocked
                                onClicked: {
                                    const text = answer.text.trim()
                                                 || (drawer.blockedKind === "limit" || drawer.blockedKind === "api_error" || drawer.blockedKind === "login"
                                                     || drawer.blockedKind === "idle"
                                                     ? answer.placeholderText : "")
                                    if (!text) { answer.forceActiveFocus(); return }
                                    if (!drawer.it.pane) { drawer.v.say(drawer.it.resumable ? qsTr("The worker's pane is gone: resume or retry it instead.") : qsTr("The worker's pane is gone: retry instead."), true); return }
                                    const id = drawer.it.id
                                    // From an offer: logged as drafted by its agent.
                                    const from = drawer.blockedKind === "question" ? drawer.boxFrom : null
                                    const question = drawer.boxQuestion
                                    drawer.v.qmMessage(drawer.it.pane, text, () => {
                                        if (drawer.boxItem !== id) {
                                            // You moved on: its box is done with, unless it's for another question.
                                            const b = drawer.boxes[id]
                                            if (b && b.question === question && b.text.trim() === text) {
                                                const all = Object.assign({}, drawer.boxes)
                                                all[id] = { question: question, sent: true, filled: b.filled }
                                                drawer.boxes = all
                                            }
                                            return
                                        }
                                        if (drawer.boxQuestion === question) drawer.boxSent = true
                                        if (answer.text.trim() === text) drawer.emptyBox()
                                    }, from ? id : "", from ? from.by : "")
                                }
                            }
                            // Advice with no reply to send: start from it, or have it drafted.
                            QueueButton {
                                objectName: "queueUseAdvice"
                                visible: !!drawer.advice && drawer.offers.length === 0
                                         && !(drawer.boxFrom && drawer.boxFrom.kind === "advice")
                                qv: drawer.v
                                text: qsTr("Edit the advice")
                                onClicked: drawer.useOffer({ key: "advice:" + (drawer.advice.at || ""), kind: "advice", by: "lead",
                                                             text: drawer.advice.text })
                            }
                            QueueButton {
                                objectName: "queueAskDraft"
                                visible: !!drawer.advice && drawer.offers.length === 0 && drawer.yoursNotes.length === 0
                                         && !drawer.busyAsking
                                qv: drawer.v
                                text: qsTr("Ask for a draft")
                                onClicked: drawer.askAgent(false)
                            }
                            // Nothing to go on yet: an agent drafts the answer
                            // (the lead, when its pane is live; else a new pane).
                            QueueButton {
                                objectName: "queueAskAgent"
                                visible: drawer.asksYou && !drawer.advised && !drawer.busyAsking
                                qv: drawer.v
                                text: qsTr("Ask an agent")
                                onClicked: drawer.askAgent(false)
                            }
                            QueueButton {
                                objectName: "queueUndoDraft"
                                visible: !!drawer.boxBefore
                                qv: drawer.v
                                text: qsTr("Put mine back")
                                onClicked: drawer.undoOffer()
                            }
                            QueueButton {
                                id: answerMore
                                objectName: "queueAnswerMore"
                                visible: drawer.asksYou && drawer.advised && !drawer.busyAsking
                                qv: drawer.v
                                text: "\u22ef"
                                onClicked: answerMenu.popup(answerMore, 0, answerMore.height)
                                ToolTip.visible: hovered
                                ToolTip.delay: 600
                                ToolTip.text: qsTr("More")
                            }
                        }
                        Menu {
                            id: answerMenu
                            objectName: "queueAnswerMenu"
                            background: Rectangle {
                                implicitWidth: drawer.v.px(220)
                                color: appTheme.surface
                                radius: Math.min(6, appTheme.radius)
                                border.color: appTheme.surface0
                            }
                            MenuItem {
                                id: secondOpinion
                                objectName: "queueSecondOpinion"
                                text: qsTr("Get a second opinion")
                                implicitHeight: drawer.v.px(32)
                                contentItem: Text {
                                    leftPadding: drawer.v.px(4)
                                    text: secondOpinion.text
                                    color: drawer.v.cText
                                    font.pixelSize: drawer.v.px(13)
                                    verticalAlignment: Text.AlignVCenter
                                }
                                background: Rectangle {
                                    color: secondOpinion.highlighted ? drawer.v.cLine : "transparent"
                                    radius: Math.min(4, appTheme.radius)
                                }
                                ToolTip.visible: hovered
                                ToolTip.delay: 600
                                ToolTip.text: qsTr("Another agent drafts an answer too. What's here stays, and so does what you wrote")
                                onTriggered: drawer.askAgent(true)
                            }
                        }
                    }
                }

                // What the risky change alarm has for its worker (riskcenter.h),
                // as the Agents panel shows it: ignoring one is done there.
                Column {
                    objectName: "queueDrawerRisks"
                    readonly property var warnings: drawer.it.pane && !drawer.readOnly
                        ? (riskCenter.revision, riskCenter.warnings(drawer.it.pane)) : []
                    visible: warnings.length > 0
                    width: parent.width
                    spacing: drawer.v.px(6)
                    Heading { text: qsTr("Risk warnings") }
                    Repeater {
                        model: parent.warnings
                        delegate: Text {
                            required property var modelData
                            objectName: "queueDrawerRisk"
                            width: parent.width
                            wrapMode: Text.WordWrap
                            textFormat: Text.PlainText
                            text: "\u26a0 " + modelData.message
                            color: modelData.counts ? appTheme.error : appTheme.warning
                            font.pixelSize: drawer.v.px(13)
                        }
                    }
                }

                // A review: its verdict stays in view, with the decision under it
                // when that's yours.
                Column {
                    objectName: "queueDrawerDecision"
                    visible: drawer.state_ === "review" && (drawer.deciding || !!drawer.v.verdict(drawer.it))
                    width: parent.width
                    spacing: drawer.v.px(10)
                    QueueVerdict {
                        objectName: "queueDrawerVerdictBanner"
                        width: parent.width
                        qv: drawer.v
                        verdict: drawer.state_ === "review" ? drawer.v.verdict(drawer.it) : ""
                        signoff: drawer.verdictSays
                    }
                    // Its lead has the verdict; or what the lead said of it.
                    Text {
                        objectName: "queueDrawerWithLead"
                        visible: drawer.state_ === "review" && !!drawer.it.lead_asked
                        width: parent.width
                        text: qsTr("With its lead: the agent that planned it has this verdict and decides first. You can decide before it does.")
                        color: drawer.v.cSub
                        wrapMode: Text.WordWrap
                        font.pixelSize: drawer.v.px(12)
                    }
                    QueueVerdict {
                        objectName: "queueDrawerLeadVerdict"
                        width: parent.width
                        qv: drawer.v
                        headline: signoff ? qsTr("From its lead") : ""
                        tone: drawer.v.cBlocked
                        glyph: "→"
                        signoff: drawer.v.leadNote(drawer.it, drawer.d)
                    }
                }
            }

            Column {
                id: midCol
                width: parent.width
                y: col.stepsAt
                spacing: col.spacing

                // Its steps, each with how long it took (queue_show's timeline).
                QueueTimeline {
                    id: timelineView
                    objectName: "queueTimeline"
                    qv: drawer.v
                    ground: drawer.color
                    visible: steps.length > 0
                    timeline: (drawer.d.id === drawer.it.id && drawer.d.timeline) || null
                    item: drawer.it
                    directories: [drawer.v.model.root, drawer.specDirectory()]
                    onOpenFile: (path) => drawer.v.openFile(path)
                    onUnresolved: (link) => drawer.v.say(qsTr("Can't open %1: no such file.").arg(link), true)
                }

                Column {
                    id: foldsCol
                    width: parent.width
                    spacing: 0
                    // The long text, each a closed row: what it was asked, then what came of it.
                    QueueFold {
                        id: specFold
                        objectName: "queueFoldSpec"
                        qv: drawer.v
                        title: qsTr("Original request")
                        visible: !!drawer.d.id
                        open: drawer.isOpen("spec")
                        onToggled: drawer.toggle("spec")
                        Markdown {
                            objectName: "queueSpec"
                            text: (drawer.d.spec || "").trim() || (drawer.d.id ? qsTr("(empty)") : "…")
                        }
                    }

                    QueueFold {
                        objectName: "queueDrawerDoneWhen"
                        qv: drawer.v
                        title: qsTr("Done when")
                        visible: !!drawer.d.id
                        open: drawer.isOpen("done_when")
                        onToggled: drawer.toggle("done_when")
                        Markdown {
                            objectName: "queueDoneWhen"
                            text: drawer.v.doneWhenOf(drawer.it, drawer.d)
                            color: drawer.v.cText
                        }
                    }

                    // How it was verified: one row, with what needs a look under it.
                    // Open, who did what (QueueVerified.qml), each line's links
                    // opening the checks, the review, the evidence or the report.
                    QueueFold {
                        id: verifiedFold
                        objectName: "queueFoldVerified"
                        visible: (drawer.verification.groups || []).length > 0 || hasPinned
                        qv: drawer.v
                        title: qsTr("How this was verified")
                        summary: drawer.verification.summary || ""
                        open: drawer.isOpen("verified")
                        onToggled: drawer.toggle("verified")
                        hasPinned: drawer.exceptions.length > 0 || drawer.checksWhy.length > 0
                        pinned: [
                            QueueExceptions {
                                objectName: "queueDrawerExceptions"
                                width: parent ? parent.width : 0
                                qv: drawer.v
                                exceptions: drawer.exceptions
                                alarm: drawer.v.checksAlarm(drawer.it, drawer.d)
                            },
                            // Why its checks failed or aren't cleared, and the next
                            // step, until the checks are open with it.
                            Text {
                                objectName: "queueDrawerChecksWhy"
                                visible: text.length > 0 && !(drawer.isOpen("verified") && drawer.isOpen("checks"))
                                width: parent ? parent.width : 0
                                text: drawer.checksWhy
                                textFormat: Text.PlainText
                                color: drawer.v.cText
                                wrapMode: Text.WordWrap
                                font.pixelSize: drawer.v.px(12)
                            }
                        ]
                        QueueVerified {
                            id: ranGroup
                            by: "cortland"
                            qv: drawer.v
                            verification: drawer.verification
                            opened: drawer.opened
                            onAsked: (what) => drawer.toggleVerified(what)
                            QueueChecks {
                                objectName: "queueDrawerChecks"
                                visible: drawer.isOpen("checks")
                                width: parent.width
                                qv: drawer.v
                                item: drawer.it
                                explain: drawer.explain
                                attempts: drawer.d.check_attempts || []
                                actions: !drawer.readOnly
                                checks: drawer.checks
                                showOutput: drawer.showOutput
                            }
                        }
                        QueueVerified {
                            id: reviewerGroup
                            by: "reviewer"
                            qv: drawer.v
                            verification: drawer.verification
                            opened: drawer.opened
                            onAsked: (what) => drawer.toggleVerified(what)
                            onFileAsked: (name) => drawer.v.openEvidenceNamed(drawer.d, name)
                            // Each verdict so far, with its sign-off or feedback.
                            Column {
                                objectName: "queueDrawerReview"
                                visible: drawer.isOpen("review")
                                width: parent.width
                                spacing: drawer.v.px(8)
                                // From before each review was kept: the item's own line.
                                Text {
                                    objectName: "queueDrawerSignoff"
                                    visible: drawer.reviews.length === 0 && text.length > 0
                                    width: parent.width
                                    text: drawer.v.verdictText(drawer.it, drawer.d)
                                    textFormat: Text.PlainText
                                    color: drawer.v.cText
                                    wrapMode: Text.Wrap
                                    font.pixelSize: drawer.v.px(13)
                                }
                                Repeater {
                                    objectName: "queueDrawerReviews"
                                    model: drawer.reviews
                                    delegate: Column {
                                        required property var modelData
                                        width: parent.width
                                        spacing: drawer.v.px(4)
                                        Text {
                                            width: parent.width
                                            // "Review 1 (opus) · accepted · left for you"; "Fix · not reviewed · accepted by you"
                                            text: modelData.by === "lead"
                                                  ? qsTr("Review %1 · %2").arg(modelData.round || 1).arg(drawer.v.reviewActionText(modelData))
                                                  : (modelData.action === "fix_accepted" ? qsTr("Fix")
                                                   : modelData.review_model
                                                   ? qsTr("Review %1 (%2)").arg(modelData.round || 1).arg(modelData.review_model)
                                                   : qsTr("Review %1").arg(modelData.round || 1))
                                                  + " · " + qsTr("%1 · %2").arg(modelData.label || modelData.verdict)
                                                  .arg(drawer.v.reviewActionText(modelData))
                                                  + ((modelData.followups || []).length ? " · " + qsTr("follow-ups %1").arg(modelData.followups.join(", ")) : "")
                                            color: drawer.v.cSub
                                            wrapMode: Text.WordWrap
                                            font.pixelSize: drawer.v.px(12)
                                        }
                                        Markdown { width: parent.width; text: String(modelData.text || "").trim() }
                                        // The feedback an escalating lead proposed.
                                        Text {
                                            visible: !!modelData.reply
                                            width: parent.width
                                            text: qsTr("Feedback the lead proposed: %1").arg(modelData.reply || "")
                                            textFormat: Text.PlainText
                                            color: drawer.v.cSub
                                            wrapMode: Text.WordWrap
                                            font.pixelSize: drawer.v.px(12)
                                        }
                                    }
                                }
                            }
                        }
                        QueueVerified {
                            id: workerGroup
                            by: "worker"
                            qv: drawer.v
                            verification: drawer.verification
                            opened: drawer.opened
                            onAsked: (what) => drawer.toggleVerified(what)
                            onFileAsked: (name) => drawer.v.openEvidenceNamed(drawer.d, name)
                            // Its evidence: pictures as thumbnails in a wrapping
                            // row, other files as links; a tap opens one.
                            Column {
                                objectName: "queueEvidence"
                                visible: drawer.isOpen("evidence") && drawer.evidenceImages.length + drawer.evidenceFiles.length > 0
                                width: parent.width
                                spacing: drawer.v.px(8)
                                Flow {
                                    visible: drawer.evidenceImages.length > 0
                                    width: parent.width
                                    spacing: drawer.v.px(8)
                                    Repeater {
                                        model: drawer.evidenceImages
                                        delegate: Column {
                                            id: thumb
                                            required property var modelData
                                            objectName: "queueEvidenceThumb:" + modelData.name
                                            width: drawer.v.px(120)
                                            spacing: drawer.v.px(4)
                                            Rectangle {
                                                width: parent.width
                                                height: drawer.v.px(80)
                                                radius: 6
                                                color: drawer.v.cLine
                                                border.width: 1
                                                border.color: thumbHover.hovered ? drawer.v.cRunning : drawer.v.cLine
                                                clip: true
                                                Image {
                                                    anchors.fill: parent
                                                    anchors.margins: 1
                                                    source: drawer.v.fileUrl(thumb.modelData.path)
                                                    sourceSize.width: drawer.v.px(240)
                                                    fillMode: Image.PreserveAspectCrop
                                                    asynchronous: true
                                                    cache: false
                                                }
                                            }
                                            Text {
                                                width: parent.width
                                                text: thumb.modelData.name
                                                color: drawer.v.cSub
                                                elide: Text.ElideMiddle
                                                font.pixelSize: drawer.v.px(11)
                                            }
                                            HoverHandler { id: thumbHover; cursorShape: Qt.PointingHandCursor }
                                            TapHandler {
                                                gesturePolicy: TapHandler.ReleaseWithinBounds
                                                onPressedChanged: drawer.v.press(pressed)
                                                onTapped: drawer.v.openEvidence(thumb.modelData)
                                            }
                                            ToolTip.visible: thumbHover.hovered
                                            ToolTip.delay: 600
                                            ToolTip.text: thumb.modelData.path
                                        }
                                    }
                                }
                                Repeater {
                                    model: drawer.evidenceFiles
                                    delegate: Item {
                                        id: fileLink
                                        required property var modelData
                                        objectName: "queueEvidenceLink:" + modelData.name
                                        width: parent.width
                                        height: fileText.implicitHeight
                                        Text {
                                            id: fileText
                                            width: parent.width
                                            text: fileLink.modelData.name
                                            color: linkHover.hovered ? drawer.v.cText : drawer.v.cRunning
                                            elide: Text.ElideMiddle
                                            font.family: drawer.v.mono
                                            font.pixelSize: drawer.v.px(12)
                                        }
                                        HoverHandler { id: linkHover; cursorShape: Qt.PointingHandCursor }
                                        TapHandler {
                                            gesturePolicy: TapHandler.ReleaseWithinBounds
                                            onPressedChanged: drawer.v.press(pressed)
                                            onTapped: drawer.v.openEvidence(fileLink.modelData)
                                        }
                                    }
                                }
                            }
                            Markdown {
                                objectName: "queueReport"
                                visible: drawer.isOpen("report")
                                width: parent.width
                                text: (drawer.d.report || "").trim()
                            }
                        }
                        QueueVerified {
                            by: "not_shown"
                            qv: drawer.v
                            verification: drawer.verification
                        }
                    }
                }

                // Its fixes, a fix of a fix set in under that one, each with the
                // actions for its state; its title opens its own drawer, which has
                // the rest. The sidebar shows them only as a count (FixBadge).
                Column {
                    objectName: "queueDrawerFixes"
                    visible: drawer.fixes.length > 0
                    width: parent.width
                    spacing: drawer.v.px(12)
                    Heading {
                        objectName: "queueDrawerFixesHeading"
                        readonly property int open: drawer.v.fixSummary(drawer.fixes).open
                        text: qsTr("Fixes") + " · " + (open > 0 ? qsTr("%1 open").arg(open) : qsTr("%1 done").arg(drawer.fixes.length))
                    }
                    Repeater {
                        model: drawer.fixes
                        delegate: Item {
                            id: fixRow
                            required property var modelData
                            readonly property var f: modelData
                            readonly property string st: f.state || ""
                            // Yours to act on: not a past run's, nor Cortland's unsent message's.
                            readonly property bool mine: !drawer.readOnly && !f.unsent
                            objectName: "queueDrawerFix:" + f.id
                            x: drawer.v.px(14) * (Math.min(3, f.depth || 1) - 1)
                            width: parent.width - x
                            height: fixCol.implicitHeight
                            Rectangle {
                                y: (fixTitle.implicitHeight / Math.max(1, fixTitle.lineCount) - height) / 2
                                width: drawer.v.px(7); height: width; radius: width / 2
                                color: drawer.v.tone(fixRow.f.role)
                            }
                            Column {
                                id: fixCol
                                x: drawer.v.px(15)
                                width: parent.width - x
                                spacing: drawer.v.px(3)
                                Item {  // a Tap right on a Text in a Flickable never fires
                                    width: parent.width
                                    height: fixTitle.implicitHeight
                                    Text {
                                        id: fixTitle
                                        objectName: "queueDrawerFixTitle:" + fixRow.f.id
                                        width: parent.width
                                        text: drawer.v.fixName(fixRow.f)
                                        textFormat: Text.PlainText
                                        color: drawer.v.cText
                                        wrapMode: Text.Wrap
                                        font.pixelSize: drawer.v.px(13)
                                        font.weight: Font.Medium
                                        font.underline: fixHover.hovered
                                    }
                                    HoverHandler { id: fixHover; cursorShape: Qt.PointingHandCursor }
                                    TapHandler {  // as QueueView's Tap
                                        gesturePolicy: TapHandler.ReleaseWithinBounds
                                        onPressedChanged: drawer.v.press(pressed)
                                        onTapped: drawer.readOnly ? drawer.v.selectPast(fixRow.f.id) : drawer.v.select(fixRow.f.id)
                                    }
                                    ToolTip.visible: fixHover.hovered
                                    ToolTip.delay: 600
                                    ToolTip.text: qsTr("Open this fix: its spec, report, checks and every action")
                                }
                                Text {
                                    objectName: "queueDrawerFixStatus:" + fixRow.f.id
                                    width: parent.width
                                    text: [fixRow.f.id, drawer.v.fixStatus(fixRow.f)].filter(x => x).join(" · ")
                                    textFormat: Text.PlainText
                                    color: drawer.v.tone(fixRow.f.role)
                                    wrapMode: Text.WordWrap
                                    font.pixelSize: drawer.v.px(12)
                                }
                                Text {  // when a draft would run
                                    objectName: "queueDrawerFixTiming:" + fixRow.f.id
                                    width: parent.width
                                    visible: text.length > 0
                                    text: fixRow.f.timing || ""
                                    textFormat: Text.PlainText
                                    color: drawer.v.cSub
                                    wrapMode: Text.WordWrap
                                    font.pixelSize: drawer.v.px(12)
                                }
                                Flow {
                                    width: parent.width
                                    topPadding: drawer.v.px(3)
                                    spacing: drawer.v.px(8)
                                    visible: fixReady.shown || fixHold.shown || fixReview.shown || fixAnswer.shown || fixRetry.shown || fixDiff.shown
                                    QueueButton {
                                        id: fixReady
                                        objectName: "queueDrawerFixReady:" + fixRow.f.id
                                        qv: drawer.v; maxWidth: fixCol.width; size: 28; primary: true
                                        shown: fixRow.mine && fixRow.st === "draft"
                                        pending: drawer.v.readyBusy(fixRow.f)
                                        reserveText: qsTr("Mark ready"); text: pending ? qsTr("Marking\u2026") : reserveText
                                        onClicked: drawer.v.markReady(fixRow.f.id)
                                    }
                                    QueueButton {
                                        id: fixHold
                                        objectName: "queueDrawerFixUnready:" + fixRow.f.id
                                        qv: drawer.v; maxWidth: fixCol.width; size: 28
                                        shown: fixRow.mine && fixRow.st === "ready" && !!fixRow.f.unready
                                        pending: drawer.v.readyBusy(fixRow.f)
                                        reserveText: qsTr("Move to draft"); text: pending ? qsTr("Moving\u2026") : reserveText
                                        onClicked: drawer.v.moveToDraft(fixRow.f.id)
                                    }
                                    QueueButton {
                                        id: fixReview
                                        objectName: "queueDrawerFixReview:" + fixRow.f.id
                                        qv: drawer.v; maxWidth: fixCol.width; size: 28; primary: true
                                        shown: fixRow.mine && fixRow.st === "review" && !drawer.v.agentReviewing(fixRow.f) && !fixRow.f.lead_asked
                                        text: qsTr("Review")
                                        onClicked: drawer.v.openReview(fixRow.f.id)
                                    }
                                    QueueButton {
                                        id: fixAnswer
                                        objectName: "queueDrawerFixAnswer:" + fixRow.f.id
                                        qv: drawer.v; maxWidth: fixCol.width; size: 28; primary: true; fill: drawer.v.cBlocked
                                        shown: fixRow.mine && fixRow.st === "blocked" && !fixRow.f.lead_asked
                                        text: qsTr("Answer\u2026")
                                        onClicked: { drawer.v.select(fixRow.f.id); drawer.focusAnswer() }
                                    }
                                    QueueButton {
                                        id: fixRetry
                                        objectName: "queueDrawerFixRetry:" + fixRow.f.id
                                        qv: drawer.v; maxWidth: fixCol.width; size: 28; primary: true; fill: drawer.v.cBlocked
                                        shown: fixRow.mine && fixRow.st === "stale"
                                        text: qsTr("Retry")
                                        onClicked: drawer.v.act("queue_retry", fixRow.f.id)
                                    }
                                    QueueButton {
                                        id: fixDiff
                                        objectName: "queueDrawerFixDiff:" + fixRow.f.id
                                        qv: drawer.v; maxWidth: fixCol.width; size: 28
                                        shown: !drawer.readOnly && drawer.hasDiff(fixRow.f)
                                        text: qsTr("Open diff")
                                        onClicked: drawer.v.openItemDiff(fixRow.f)
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Its stack's (or loose item's) PR: where the accepted work
            // stands and the one next step, as its card says it
            // (queue_show's integration; docs/queue.md, "The next step").
            Column {
                id: integrationCol
                // Its next step is yours: with what needs you, above the steps.
                readonly property bool yours: !drawer.readOnly && !!nx && !!nx.label && !!nx.enabled && nx.action !== "view_pr"
                y: yours ? col.prAt : col.afterSteps
                objectName: "queueDrawerIntegration"
                readonly property var integ: (drawer.d.id === drawer.it.id && drawer.d.integration) || null
                readonly property var nx: integ ? drawer.v.model.nextStep(integ) : null
                readonly property string unit: integ ? integ.unit : ""
                visible: !!integ
                width: parent.width
                spacing: drawer.v.px(8)
                Heading { text: integrationCol.integ && integrationCol.integ.kind === "stack"
                                ? qsTr("Stack PR · %1").arg(integrationCol.integ.title) : qsTr("PR") }
                QueueNext {
                    id: integrationNext
                    width: parent.width
                    qv: drawer.v
                    unit: integrationCol.unit
                    next: integrationCol.nx
                    readOnly: drawer.readOnly
                }
                Flow {
                    width: parent.width
                    spacing: drawer.v.px(8)
                    visible: !drawer.readOnly && !!integrationCol.nx && !!integrationCol.nx.label
                    QueueButton {
                        objectName: "queueDrawerNext"
                        qv: drawer.v
                        readonly property bool unsure: drawer.v.prPhase(integrationCol.unit) === "unsure"
                        readonly property bool confirming: !!drawer.v.confirmPush && drawer.v.confirmPush.stack === integrationCol.unit
                        visible: !!integrationCol.nx && !!integrationCol.nx.label && !confirming
                        enabled: !drawer.v.prBusy(integrationCol.unit)
                                 && (unsure || (!!integrationCol.nx && !!integrationCol.nx.enabled))
                        text: drawer.v.prLabel(integrationCol.unit, integrationCol.nx ? integrationCol.nx.label : "",
                                               integrationCol.nx ? integrationCol.nx.action : "")
                        primary: !!integrationCol.nx && integrationCol.nx.action !== "view_pr" && !integrationNext.atWork
                        onClicked: drawer.v.runNext(integrationCol.unit, integrationCol.nx)
                    }
                    QueueButton {
                        objectName: "queueDrawerAlso"
                        qv: drawer.v
                        readonly property var also: (integrationCol.nx || {}).also || null
                        visible: !!also
                        enabled: !drawer.v.prBusy(integrationCol.unit) && !!also && !!also.enabled
                        text: !also ? "" : drawer.v.prPhase(integrationCol.unit) === "rerunning"
                              ? drawer.v.prLabel(integrationCol.unit, also.label, also.action) : also.label
                        onClicked: drawer.v.runNext(integrationCol.unit, also)
                    }
                    QueueButton {
                        objectName: "queueDrawerUpdate"
                        qv: drawer.v
                        readonly property var update: (integrationCol.nx || {}).update || null
                        visible: !!update
                        enabled: !drawer.v.prBusy(integrationCol.unit) && !!update && !!update.enabled
                        text: !update ? "" : drawer.v.prPhase(integrationCol.unit) === "branching"
                              ? drawer.v.prLabel(integrationCol.unit, update.label, update.action) : update.label
                        onClicked: drawer.v.runNext(integrationCol.unit, update)
                    }
                    QueueButton {
                        objectName: "queueDrawerPushAnyway"
                        qv: drawer.v
                        visible: !!drawer.v.confirmPush && drawer.v.confirmPush.stack === integrationCol.unit
                        enabled: !drawer.v.prBusy(integrationCol.unit)
                        text: drawer.v.prLabel(integrationCol.unit, qsTr("Update PR")); primary: true
                        onClicked: drawer.v.openStackPr(integrationCol.unit, drawer.v.confirmPush.expect, true)
                    }
                    QueueButton {
                        qv: drawer.v
                        visible: !!drawer.v.confirmPush && drawer.v.confirmPush.stack === integrationCol.unit
                        enabled: !drawer.v.prBusy(integrationCol.unit)
                        text: qsTr("Cancel")
                        onClicked: drawer.v.confirmPush = null
                    }
                }
                Text {
                    objectName: "queueDrawerPrProblem"
                    visible: !drawer.readOnly && text.length > 0
                    width: parent.width
                    text: drawer.v.prProblem(integrationCol.unit, integrationCol.nx)
                    color: drawer.v.cDanger
                    wrapMode: Text.WordWrap
                    font.pixelSize: drawer.v.px(12)
                }
            }

            // The lead's answers (docs/queue.md, "The lead"): what it decided
            // for the worker, so you read decisions instead of relaying them,
            // and can overrule the last one.

            Column {
                id: tailCol
                width: parent.width
                y: col.tailAt
                spacing: col.spacing

                Column {
                    objectName: "queueLeadAnswers"
                    visible: drawer.answers.length > 0
                    width: parent.width
                    spacing: drawer.v.px(8)
                    Heading { text: drawer.anyYours ? qsTr("Answers") : qsTr("The lead's answers") }
                    Repeater {
                        model: drawer.answers
                        delegate: Column {
                            required property var modelData
                            required property int index
                            width: parent.width
                            spacing: drawer.v.px(4)
                            Text {
                                objectName: "queueLeadAnswer"
                                width: parent.width
                                wrapMode: Text.WordWrap
                                textFormat: Text.PlainText
                                text: modelData.kind === "answer" && modelData.by === "you"
                                      ? (modelData.drafted_by
                                         ? qsTr("Answered by you, drafted by %1: %2").arg(drawer.draftByName(modelData.drafted_by)).arg(modelData.text)
                                         : qsTr("Answered by you: %1").arg(modelData.text))
                                      : modelData.kind === "answer" ? qsTr("Answered by lead: %1").arg(modelData.text)
                                      : modelData.kind === "escalate" ? qsTr("Escalated by lead: %1").arg(modelData.text)
                                      : modelData.kind === "overrule" ? qsTr("Overruled by you: %1").arg(modelData.text)
                                                                      : modelData.text
                                color: drawer.v.cText
                                font.pixelSize: drawer.v.px(13)
                                font.weight: modelData.kind === "overrule" ? Font.DemiBold : Font.Normal
                            }
                            Text {
                                visible: (modelData.question || "").length > 0
                                width: parent.width
                                wrapMode: Text.WordWrap
                                textFormat: Text.PlainText
                                maximumLineCount: 3
                                elide: Text.ElideRight
                                text: qsTr("Asked: %1").arg((modelData.question || "").trim())
                                color: drawer.v.cSub
                                font.pixelSize: drawer.v.px(11)
                            }
                        }
                    }
                    QueueButton {
                        objectName: "queueOverrule"
                        // Only while the worker works on the answer (or waits again):
                        // in review, Send back carries a correction.
                        visible: (drawer.state_ === "running" || drawer.state_ === "blocked")
                                 && drawer.lastLeadAnswer >= 0 && !drawer.overruling
                        qv: drawer.v
                        text: qsTr("Overrule…")
                        onClicked: { drawer.overruling = true; Qt.callLater(() => overruleText.forceActiveFocus()) }
                    }
                    ThemedTextArea {
                        id: overruleText
                        objectName: "queueOverruleText"
                        visible: drawer.overruling
                        width: parent.width
                        implicitHeight: drawer.v.px(64)
                        radius: 8
                        placeholderText: qsTr("Your correction: the worker gets it as overruling the lead…")
                    }
                    Flow {
                        visible: drawer.overruling
                        width: parent.width
                        spacing: drawer.v.px(8)
                        QueueButton {
                            objectName: "queueSendOverrule"
                            qv: drawer.v
                            text: qsTr("Send correction")
                            primary: true
                            onClicked: {
                                const text = overruleText.text.trim()
                                if (!text) { overruleText.forceActiveFocus(); return }
                                const id = drawer.it.id
                                drawer.v.act("queue_overrule", id, { text: text }, () => {
                                    if (drawer.v.selected === id) {
                                        overruleText.text = ""
                                        drawer.overruling = false
                                    }
                                    drawer.v.say(qsTr("Sent to the worker as a correction."), false)
                                })
                            }
                        }
                        QueueButton {
                            qv: drawer.v
                            text: qsTr("Cancel")
                            onClicked: { overruleText.text = ""; drawer.overruling = false }
                        }
                    }
                }

                Column {
                    width: parent.width
                    spacing: drawer.v.px(8)
                    Field { label: qsTr("Worker"); value: drawer.it.worker || drawer.v.status.default_worker || "" }
                    // Its lead, beside its label as a Field is, or under it with the
                    // whole row where the label's column would leave it too little.
                    Item {
                        id: leadField
                        readonly property bool tight: width - drawer.v.px(84) < drawer.v.px(110)
                        visible: !!drawer.leadPane
                        width: parent.width
                        height: drawerLead.y + drawerLead.height
                        Text {
                            id: leadHeading
                            text: qsTr("Lead")
                            color: drawer.v.cSub
                            font.pixelSize: drawer.v.px(13)
                        }
                        QueueLeadLine {
                            id: drawerLead
                            objectName: "queueDrawerLead"
                            x: leadField.tight ? 0 : drawer.v.px(84)
                            y: leadField.tight ? leadHeading.height + drawer.v.px(2) : 0
                            width: leadField.width - x
                            qv: drawer.v
                            leadPane: drawer.leadPane
                            target: drawer.leadTarget
                            canChange: drawer.canChangeLead
                            asks: drawer.canChangeLead
                            prefix: false
                            size: 13
                        }
                    }
                    // What the item's own front matter changes about how it runs,
                    // so Mark ready isn't blind to it.
                    Field {
                        objectName: "queueDrawerReviewBy"
                        visible: !!drawer.it.review_by
                        label: qsTr("Reviewer"); value: drawer.it.review_by || ""
                    }
                    Field {
                        objectName: "queueDrawerReviewMode"
                        visible: !!drawer.it.review
                        label: qsTr("Review"); value: drawer.it.review || ""; mono: false
                    }
                    Field {
                        objectName: "queueDrawerWeakenedAllowed"
                        visible: !!drawer.it.weakened_tests
                        label: qsTr("Allows"); value: qsTr("weakened tests: an agent may accept them"); mono: false
                    }
                    Field {
                        objectName: "queueDrawerSandbox"
                        readonly property string network: drawer.d.network_mode === "offline" ? qsTr("offline")
                                                          : drawer.d.network_mode === "listed" ? qsTr("network: only listed hosts")
                                                          : drawer.d.network_mode === "open" ? qsTr("network: open") : ""
                        readonly property string writes: (drawer.it.sandbox_allow || []).length > 0
                                                         ? qsTr("on, and it may write: %1").arg(drawer.it.sandbox_allow.join(", ")) : ""
                        visible: drawer.it.sandbox === false || writes.length > 0 || network.length > 0
                        label: qsTr("Sandbox")
                        value: drawer.it.sandbox === false ? qsTr("off: it runs unsandboxed")
                               : !network ? writes : writes ? writes + "; " + network : qsTr("on, %1").arg(network)
                        mono: false
                    }
                    Field {
                        objectName: "queueDrawerRefused"
                        visible: drawer.state_ !== "blocked" && (drawer.d.refused_hosts || []).length > 0
                        label: qsTr("Refused")
                        value: (drawer.d.refused_hosts || []).map(h => h.port === 443 ? h.host : h.host + ":" + h.port).join(", ")
                    }
                    Field { label: qsTr("Branch"); value: drawer.it.branch || qsTr("made at start") }
                    Field { objectName: "queueDrawerDiff"; visible: !!drawer.it.diff; label: qsTr("Diff"); value: drawer.it.diff || "" }
                    Field { label: qsTr("Base"); value: drawer.baseText() }
                    Field { label: qsTr("After"); value: drawer.afterOf(); mono: false }
                    Field { objectName: "queueDrawerTiming"; visible: value.length > 0; label: qsTr("Runs"); value: drawer.it.timing || ""; mono: false }
                    Field {
                        objectName: "queueDrawerPaths"
                        visible: (drawer.it.paths || []).length > 0
                        label: qsTr("Plans"); value: (drawer.it.paths || []).join(", ")
                    }
                    // What else touches the same files (docs/queue.md, "Overlapping
                    // work"): advice, so in the quiet colours; nothing waits for it.
                    Field {
                        objectName: "queueDrawerOverlap"
                        readonly property var o: drawer.readOnly ? null : drawer.it.overlap || null
                        visible: !!o
                        label: qsTr("Overlap")
                        value: o ? (o.with || []).map(w => w.text + ". " + w.advice).concat(o.summary ? [o.summary] : []).join("\n") : ""
                        mono: false
                    }
                    Field {
                        visible: !!drawer.it.behind_text && drawer.it.behind > 0
                        label: qsTr("Behind"); value: drawer.it.behind_text || ""; mono: false
                    }
                    Field {
                        objectName: "queueDrawerUncommitted"
                        visible: !(drawer.it.uncommitted || []).length && !!drawer.it.commit_note
                        label: qsTr("Leftover"); value: qsTr("Cortland %1").arg(drawer.it.commit_note || ""); mono: false
                    }
                    Field {
                        // Uncommitted changes in it are among its exceptions.
                        visible: !!drawer.it.worktree_note && !/uncommitted changes$/.test(drawer.it.worktree_note)
                        label: qsTr("Worktree"); value: drawer.it.worktree_note || ""; mono: false
                    }
                    Field {
                        objectName: "queueDrawerFinished"
                        visible: drawer.readOnly && !!drawer.it.finished
                        label: drawer.state_ === "dropped" ? qsTr("Dropped") : qsTr("Accepted")
                        value: drawer.v.dayText(drawer.it.finished)
                               + (drawer.it.accepted_by === "agent" ? " · " + qsTr("by agent")
                                  : drawer.it.accepted_by === "lead" ? " · " + qsTr("by the lead")
                                  : drawer.it.accepted_by === "you" ? " · " + qsTr("by you") : "")
                        mono: false
                    }
                    Field {
                        objectName: "queueDrawerPr"
                        visible: drawer.prUrl.length > 0
                        label: qsTr("PR"); value: drawer.prUrl
                    }
                }
            }

            // The actions for its state. A review to decide: up with its verdict.
            Column {
                id: actionsCol
                y: drawer.deciding ? col.decideAt : col.endAt
                width: parent.width
                spacing: drawer.v.px(10)

                Text {
                    visible: drawer.deciding
                    objectName: "queueFeedbackLabel"
                    text: drawer.fromLead ? qsTr("Feedback for the worker, proposed by the lead, not sent: edit it, then Send back")
                                          : qsTr("Feedback for the worker (Send back)")
                    width: parent.width
                    wrapMode: Text.WordWrap
                    color: drawer.v.cSub
                    font.pixelSize: drawer.v.px(12)
                }
                ThemedTextArea {
                    id: feedback
                    objectName: "queueFeedback"
                    visible: drawer.deciding
                    width: parent.width
                    implicitHeight: drawer.v.px(84)
                    radius: 8
                    placeholderText: qsTr("What to fix…")
                    onTextChanged: if (!text.trim()) drawer.fromLead = false
                }
                Flow {
                    width: parent.width
                    spacing: drawer.v.px(8)
                    // review
                    QueueButton { objectName: "queueDrawerAccept"; qv: drawer.v; shown: drawer.deciding; text: qsTr("Accept")
                        primary: drawer.v.acceptRecommended(drawer.it); fill: drawer.v.verdict(drawer.it) ? drawer.v.cDone : drawer.v.cNeeds
                        onClicked: drawer.v.accept(drawer.it.id) }
                    QueueButton { objectName: "queueDrawerAcceptNext"; qv: drawer.v; text: qsTr("Accept & start next")
                        readonly property var next: drawer.deciding ? drawer.v.nextDraftAfter(drawer.it.id) : null
                        shown: next !== null && !drawer.readOnly
                        onClicked: drawer.v.acceptAndStartNext(drawer.it.id)
                        ToolTip.visible: hovered
                        ToolTip.delay: 600
                        ToolTip.text: next ? qsTr("Accept, then mark %1 ready").arg(next.label || next.title) : "" }
                    QueueButton { objectName: "queueDrawerSendBack"; qv: drawer.v; shown: drawer.deciding; text: qsTr("Send back")
                        primary: drawer.v.verdict(drawer.it) === "send_back"; fill: drawer.v.cDanger
                        onClicked: drawer.v.sendBack(drawer.it.id, feedback) }
                    // While the agent reviews: the escape, behind a menu, as
                    // deciding early races its verdict unless it's stopped first.
                    // Change lead… too, while anything of it is left to lead.
                    QueueButton { id: reviewMore; objectName: "queueDrawerReviewMore"; qv: drawer.v; text: "\u22ef"
                        shown: drawer.agentReviewing || drawer.canChangeLead
                        onClicked: (drawer.agentReviewing ? reviewMenu : leadMenu).popup(reviewMore, 0, reviewMore.height)
                        ToolTip.visible: hovered
                        ToolTip.delay: 600
                        ToolTip.text: drawer.agentReviewing && drawer.it.waits_for_window
                                      ? qsTr("Its review starts once a Cortland window is open")
                                      : drawer.agentReviewing ? qsTr("The agent is reviewing it: its verdict comes first")
                                                            : qsTr("More") }
                    QueueButton { qv: drawer.v; shown: !drawer.readOnly && (drawer.state_ === "review" || drawer.state_ === "done"); text: qsTr("Add fix")
                        onClicked: drawer.v.addFix(drawer.it) }
                    // draft and ready
                    QueueButton { objectName: "queueDrawerReady"; qv: drawer.v; shown: !drawer.readOnly && drawer.state_ === "draft"; primary: true
                        enabled: !drawer.v.readyBusy(drawer.it)
                        reserveText: qsTr("Mark ready"); text: enabled ? reserveText : qsTr("Marking\u2026")
                        onClicked: drawer.v.markReady(drawer.it.id) }
                    // A ready item that hasn't started: hold it as a draft
                    // (cortlandd checks again, and says why if it's too late).
                    QueueButton { objectName: "queueDrawerUnready"; qv: drawer.v
                        enabled: !drawer.v.readyBusy(drawer.it)
                        reserveText: qsTr("Move to draft"); text: enabled ? reserveText : qsTr("Moving\u2026")
                        shown: !drawer.readOnly && drawer.state_ === "ready" && !!drawer.it.unready
                        onClicked: drawer.v.moveToDraft(drawer.it.id)
                        ToolTip.visible: hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Hold it: back to draft before it starts. The runner and other items go on; Mark ready lets it run") }
                    QueueButton { qv: drawer.v; shown: !drawer.readOnly && (drawer.state_ === "draft" || drawer.state_ === "ready"); text: qsTr("Edit spec")
                        onClicked: drawer.v.openFile(drawer.it.file) }
                    // stale
                    QueueButton { qv: drawer.v; shown: !drawer.readOnly && drawer.state_ === "stale"; text: qsTr("Retry"); primary: true
                        fill: drawer.v.cBlocked
                        onClicked: drawer.v.act("queue_retry", drawer.it.id) }
                    // the worker and its work
                    QueueButton { qv: drawer.v; text: qsTr("Open diff")
                        shown: drawer.hasDiff(drawer.it)
                        onClicked: drawer.v.openItemDiff(drawer.it) }
                    QueueButton { qv: drawer.v; text: drawer.showOutput ? qsTr("Hide check output") : qsTr("Check output")
                        shown: drawer.checks.some(c => (c.output_tail || "").length > 0)
                        onClicked: {
                            drawer.showOutput = !drawer.showOutput
                            if (drawer.showOutput) drawer.scrollToVerified("checks")
                        } }
                    QueueButton { objectName: "queueDrawerOpen"; qv: drawer.v; text: qsTr("Open")
                        shown: drawer.v.hasWorkers(drawer.it)
                        onClicked: drawer.v.openItem(drawer.it.id)
                        ToolTip.visible: hovered
                        ToolTip.delay: 600
                        ToolTip.text: drawer.v.openTip }
                    QueueButton { objectName: "queueDrawerResume"; qv: drawer.v; text: qsTr("Resume")
                        shown: !drawer.readOnly && drawer.v.canResume(drawer.it)
                        primary: !!drawer.it.timed_out
                        onClicked: drawer.v.resume(drawer.it.id)
                        ToolTip.visible: hovered
                        ToolTip.delay: 600
                        ToolTip.text: drawer.v.resumeTip(drawer.it) }
                    QueueButton { qv: drawer.v; text: qsTr("Retry")
                        shown: !drawer.readOnly && (drawer.state_ === "review" || drawer.state_ === "blocked")
                        onClicked: drawer.v.act("queue_retry", drawer.it.id) }
                    // Two taps: Drop, then "Click again to drop" (filled red,
                    // for 5 s). As wide as the armed label from the start, so it
                    // stays under the second tap. Moving off it doesn't disarm it.
                    QueueButton { objectName: "queueDrawerDrop"; qv: drawer.v; danger: true
                        text: drawer.confirmDrop ? qsTr("Click again to drop") : drawer.dropLapsed ? qsTr("Not dropped") : qsTr("Drop")
                        primary: drawer.confirmDrop; fill: drawer.v.cDanger
                        reserveText: qsTr("Click again to drop")
                        shown: !drawer.readOnly && drawer.state_ !== "done" && drawer.state_ !== "dropped" && drawer.state_ !== ""
                        Behavior on color { ColorAnimation { duration: 150 } }
                        onClicked: {
                            if (!drawer.confirmDrop) {
                                drawer.confirmDrop = true; drawer.dropLapsed = false
                                dropLapsedTimer.stop(); dropTimer.restart(); return
                            }
                            drawer.confirmDrop = false
                            dropTimer.stop()
                            const id = drawer.it.id
                            drawer.v.act("queue_drop", id, {}, () => { if (drawer.v.selected === id) drawer.v.closeDrawer() },
                                         (err) => drawer.v.say(err ? qsTr("Couldn't drop %1: %2").arg(id).arg(err)
                                                                   : qsTr("Couldn't drop %1.").arg(id), true))
                        } }
                }
                // While the agent reviews: Decide without the reviewer, and Change lead….
                Menu {
                    id: reviewMenu
                    objectName: "queueDrawerReviewMenu"
                    background: Rectangle {
                        implicitWidth: drawer.v.px(220)
                        color: appTheme.surface
                        radius: Math.min(6, appTheme.radius)
                        border.color: appTheme.surface0
                    }
                    MenuItem {
                        id: decideItem
                        objectName: "queueDrawerDecide"
                        text: qsTr("Decide without the reviewer")
                        implicitHeight: drawer.v.px(32)
                        contentItem: Text {
                            leftPadding: drawer.v.px(4)
                            text: decideItem.text
                            color: drawer.v.cText
                            font.pixelSize: drawer.v.px(13)
                            verticalAlignment: Text.AlignVCenter
                        }
                        background: Rectangle {
                            color: decideItem.highlighted ? drawer.v.cLine : "transparent"
                            radius: Math.min(4, appTheme.radius)
                        }
                        ToolTip.visible: hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Stops the reviewer (its pane closes), then Accept and Send back are yours")
                        onTriggered: drawer.v.decideWithoutReviewer(drawer.it.id)
                    }
                    ChangeLeadItem { objectName: "queueDrawerChangeLeadReviewing" }
                }
                // Otherwise: Change lead… alone.
                Menu {
                    id: leadMenu
                    objectName: "queueDrawerLeadMenu"
                    background: Rectangle {
                        implicitWidth: drawer.v.px(220)
                        color: appTheme.surface
                        radius: Math.min(6, appTheme.radius)
                        border.color: appTheme.surface0
                    }
                    ChangeLeadItem { objectName: "queueDrawerChangeLead" }
                }
                Text {
                    objectName: "queueDrawerNotice"
                    visible: drawer.v.notice.length > 0
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: drawer.v.notice
                    color: drawer.v.noticeIsError ? drawer.v.cDanger : drawer.v.cSub
                    font.pixelSize: drawer.v.px(12)
                }
            }
        }
    }
}
