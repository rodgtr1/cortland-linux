import QtQuick
import QtQuick.Controls

// The compact review box (QueueView.qml), opened from a Needs you review
// card: a decision, not the details. Over the dimmed panel: the item's
// title and where it sits, its checks' result (Check output on demand), the
// agent review's verdict and sign-off (its feedback fills the feedback box
// when it would send it back), what it's done when, the worker's report in a
// line, a feedback box, and Accept,
// Send back and View diff (the drawer's own actions: QueueView.accept,
// sendBack, openItemDiff). Full details opens the drawer on it; a tap
// outside, the X or Escape closes it.
Item {
    id: box
    objectName: "queueReviewBox"
    property var queueView
    readonly property var v: queueView
    readonly property var it: v.sel || ({})
    readonly property var d: v.detail || ({})
    readonly property var checks: d.checks_results || []
    property bool showOutput: false

    visible: v.reviewOpen || opacity > 0
    opacity: v.reviewOpen ? 1 : 0
    Behavior on opacity { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }

    function focusFeedback() { Qt.callLater(() => { feedback.forceActiveFocus(); box.scrollToFeedback() }) }
    function scrollToFeedback() {
        const bottom = feedback.mapToItem(col, 0, 0).y + col.y + feedback.height + v.px(56)
        if (bottom > flick.contentY + flick.height)
            flick.contentY = Math.min(Math.max(0, flick.contentHeight - flick.height), bottom - flick.height)
    }

    // A text link. Its handlers sit on an Item around the Text: a Text
    // takes the press from a TapHandler on itself, which then never taps.
    component Link: Item {
        id: link
        property alias text: label.text
        signal tapped()
        implicitWidth: label.implicitWidth
        implicitHeight: label.implicitHeight
        width: implicitWidth
        height: implicitHeight
        Text {
            id: label
            color: linkHover.hovered ? box.v.cText : box.v.cRunning
            font.pixelSize: box.v.px(12)
            font.weight: Font.Medium
        }
        HoverHandler { id: linkHover; cursorShape: Qt.PointingHandCursor }
        TapHandler {
            gesturePolicy: TapHandler.ReleaseWithinBounds
            onPressedChanged: box.v.press(pressed)
            onTapped: link.tapped()
        }
    }

    Connections {
        target: box.v
        function onSelectedChanged() {
            box.newBox("")
            box.prefill()
            box.showOutput = false
            flick.contentY = 0
        }
    }
    // The reviewer would send it back (review: suggest): its feedback fills
    // Send back, once per review, for you to edit and send.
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
        const review = it.state === "review" ? key : ""
        if (it.id && boxFor !== review) newBox(review)
        if (!v.detailIsCurrent(it, d)) return
        // Feedback a Send back couldn't deliver (no worker, none resumed):
        // kept on the item, and filled in to try again with.
        if (it.state === "review" && d.id === it.id && d.unsent_feedback && prefilledFor !== key + ":unsent") {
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
        if (it.state !== "review" || it.verdict !== "send_back" || prefilledFor === key || prefilledFor === key + ":unsent" || d.id !== it.id) return
        const text = v.verdictText(it, d)
        if (!text) return
        prefilledFor = key
        if (!feedback.text.trim()) { feedback.text = text; filled = feedback.text; fromLead = false }
    }
    onItChanged: prefill()
    onDChanged: prefill()

    // The dimmed panel: a tap on it closes the box (and acts on nothing under it).
    Rectangle {
        anchors.fill: parent
        color: Qt.rgba(0, 0, 0, appTheme.dark ? 0.45 : 0.25)
        MouseArea {
            objectName: "queueReviewScrim"
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
            onPressed: box.v.activated()
            onClicked: box.v.closeDrawer()
            onWheel: (wheel) => wheel.accepted = true
        }
    }

    Rectangle {
        id: card
        objectName: "queueReviewCard"
        readonly property real margin: box.v.px(box.v.narrow ? 12 : 32)
        width: box.v.narrow ? parent.width - 2 * margin : Math.min(box.v.px(560), parent.width - 2 * margin)
        height: Math.min(col.implicitHeight + 2 * col.y, parent.height - 2 * margin)
        anchors.horizontalCenter: parent.horizontalCenter
        y: box.v.narrow ? margin : Math.max(margin, (parent.height - height) * 0.35)
        radius: box.v.px(14)
        color: appTheme.mantle
        border.width: 1
        border.color: box.v.cBorder
        scale: box.v.reviewOpen ? 1 : 0.98
        Behavior on scale { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }

        // Under the content: a tap on the card stays on it (not the scrim's).
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            hoverEnabled: true
            onPressed: box.v.activated()
        }

        Flickable {
            id: flick
            anchors.fill: parent
            contentWidth: width
            contentHeight: col.implicitHeight + 2 * col.y
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            Column {
                id: col
                x: box.v.px(box.v.narrow ? 16 : 22)
                y: box.v.px(box.v.narrow ? 14 : 20)
                width: flick.width - 2 * x
                spacing: box.v.px(16)

                // Review · where, the title; and the X.
                Item {
                    width: parent.width
                    height: Math.max(head.implicitHeight, close.height)
                    Column {
                        id: head
                        width: parent.width - close.width - 12
                        spacing: box.v.px(6)
                        Text {
                            width: parent.width
                            elide: Text.ElideRight
                            textFormat: Text.StyledText
                            text: qsTr("Review") + "<font color='" + box.v.cSub + "'> · "
                                  + box.v.esc(box.v.placeOf(box.it)) + "</font>"
                            color: box.v.cNeeds
                            font.pixelSize: box.v.px(12)
                            font.weight: Font.Medium
                        }
                        Text {
                            objectName: "queueReviewTitle"
                            width: parent.width
                            text: box.v.titleOf(box.it)
                            textFormat: Text.PlainText
                            color: box.v.cText
                            wrapMode: Text.Wrap
                            font.pixelSize: box.v.px(box.v.narrow ? 16 : 18)
                            font.weight: Font.DemiBold
                        }
                    }
                    Rectangle {
                        id: close
                        objectName: "queueReviewClose"
                        anchors.right: parent.right
                        width: 32; height: 32; radius: 16
                        color: closeHover.hovered ? box.v.cLine : "transparent"
                        VectorIcon {
                            anchors.centerIn: parent
                            width: 14; height: 14
                            svg: '<path d="M6 6l12 12M18 6L6 18"/>'
                            color: box.v.cSub
                            strokeWidth: 2.2
                        }
                        HoverHandler { id: closeHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler {  // as QueueView's Tap
                            gesturePolicy: TapHandler.ReleaseWithinBounds
                            onPressedChanged: box.v.press(pressed)
                            onTapped: box.v.closeDrawer()
                        }
                    }
                }

                // Checks: the result in a line; Check output lists each one.
                Column {
                    width: parent.width
                    spacing: box.v.px(8)
                    Item {
                        width: parent.width
                        height: Math.max(checksText.implicitHeight, outputLink.visible ? outputLink.implicitHeight : 0)
                        Rectangle {
                            anchors.verticalCenter: parent.verticalCenter
                            width: box.v.px(7); height: width; radius: width / 2
                            color: box.v.checksTone(box.it)
                        }
                        Text {
                            id: checksText
                            objectName: "queueReviewChecks"
                            x: box.v.px(15)
                            width: parent.width - x - (outputLink.visible ? outputLink.implicitWidth + box.v.px(12) : 0)
                            anchors.verticalCenter: parent.verticalCenter
                            text: box.v.checksLine(box.it) + (box.it.diff ? "  ·  " + box.it.diff : "")
                            color: box.it.checks === "fail" ? box.v.cDanger : box.v.cText
                            wrapMode: Text.Wrap
                            maximumLineCount: 2
                            elide: Text.ElideRight
                            font.pixelSize: box.v.px(13)
                        }
                        Link {
                            id: outputLink
                            objectName: "queueReviewCheckOutput"
                            visible: box.checks.length > 0
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: box.showOutput ? qsTr("Hide output") : qsTr("Check output")
                            onTapped: box.showOutput = !box.showOutput
                        }
                    }
                    // Failing, or a pass that isn't cleared: why, and the
                    // next step (queueexplain.h), with each check; Check
                    // output adds what each printed.
                    QueueChecks {
                        objectName: "queueReviewCheckList"
                        visible: box.showOutput || ((box.it.checks === "fail" || box.it.checks === "pass")
                                                    && !!explain && !explain.cleared)
                        width: parent.width
                        qv: box.v
                        item: box.it
                        explain: (box.d.id === box.it.id && box.d.checks_explain) || box.it.checks_explain || null
                        attempts: box.d.check_attempts || []
                        showHeadline: false
                        checks: box.checks
                        showOutput: box.showOutput
                    }
                }

                // Weakened tests in its change, unless the verdict below says
                // them (an agent's accept held for you).
                Text {
                    objectName: "queueReviewWeakened"
                    visible: text.length > 0 && !box.v.verdictText(box.it, box.d).includes(text)
                    width: parent.width
                    text: box.it.weakened_text || ""
                    textFormat: Text.PlainText
                    color: box.v.cNeeds
                    wrapMode: Text.Wrap
                    font.pixelSize: box.v.px(13)
                }

                // The agent review: running, then its verdict and sign-off,
                // in the verdict's colour (QueueVerdict.qml).
                Text {
                    objectName: "queueReviewVerdict"
                    visible: box.it.agent_review === "reviewing" && text.length > 0
                    width: parent.width
                    text: box.v.reviewLine(box.it)
                    color: box.v.cText
                    wrapMode: Text.Wrap
                    font.pixelSize: box.v.px(13)
                    font.weight: Font.Medium
                }
                QueueVerdict {
                    objectName: "queueReviewVerdictBanner"
                    width: parent.width
                    qv: box.v
                    verdict: box.it.agent_review === "reviewing" ? "" : (box.it.verdict || "")
                    detail: box.v.verdictDetail(box.it)
                    signoff: box.v.verdictText(box.it, box.d)
                }
                // What its lead said of that verdict, or why the lead didn't decide it.
                QueueVerdict {
                    objectName: "queueReviewLeadNote"
                    width: parent.width
                    qv: box.v
                    headline: signoff ? qsTr("From its lead") : ""
                    tone: box.v.cBlocked
                    glyph: "→"
                    signoff: box.v.leadNote(box.it, box.d)
                }

                // What was asked, to judge the result against.
                Column {
                    width: parent.width
                    spacing: box.v.px(6)
                    Text {
                        text: qsTr("Done when")
                        color: box.v.cSub
                        font.pixelSize: box.v.px(12)
                        font.weight: Font.DemiBold
                    }
                    QueueMarkdown {
                        objectName: "queueReviewDoneWhen"
                        qv: box.v
                        text: box.v.doneWhenOf(box.it, box.d)
                        color: box.v.cText
                        directories: [box.v.model.root]
                        onOpenUrl: (url) => Qt.openUrlExternally(url)
                        onOpenFile: (path) => box.v.openFile(path)
                        onUnresolved: (link) => box.v.say(qsTr("Can't open %1: no such file.").arg(link), true)
                    }
                }

                // The worker's report, in a line; and its evidence, a link
                // to the drawer's Evidence ("3 screenshots").
                Column {
                    width: parent.width
                    spacing: box.v.px(6)
                    // The link beside Report, or under it when both don't fit.
                    Item {
                        id: reportHead
                        readonly property bool below: evidenceLink.visible
                            && reportLabel.implicitWidth + box.v.px(12) + evidenceLink.implicitWidth > width
                        width: parent.width
                        height: below ? evidenceLink.y + evidenceLink.height
                                      : Math.max(reportLabel.implicitHeight, evidenceLink.visible ? evidenceLink.implicitHeight : 0)
                        Text {
                            id: reportLabel
                            objectName: "queueReviewReportLabel"
                            text: qsTr("Report")
                            color: box.v.cSub
                            font.pixelSize: box.v.px(12)
                            font.weight: Font.DemiBold
                        }
                        Link {
                            id: evidenceLink
                            objectName: "queueReviewEvidence"
                            visible: text.length > 0
                            x: reportHead.below ? 0 : parent.width - width
                            y: reportHead.below ? reportLabel.implicitHeight + box.v.px(4) : 0
                            text: box.v.evidenceLine(box.d)
                            onTapped: box.v.showEvidence()
                        }
                    }
                    Text {
                        objectName: "queueReviewSummary"
                        width: parent.width
                        text: box.v.reportSummary(box.d.report)
                              || (box.d.id ? qsTr("No report.") : "…")
                        color: box.v.cText
                        wrapMode: Text.Wrap
                        maximumLineCount: 3
                        elide: Text.ElideRight
                        lineHeight: 1.15
                        font.pixelSize: box.v.px(13)
                    }
                }

                Text {
                    objectName: "queueReviewFromLead"
                    visible: box.fromLead
                    width: parent.width
                    text: qsTr("Proposed by the lead, not sent: edit it, then Send back")
                    color: box.v.cSub
                    wrapMode: Text.Wrap
                    font.pixelSize: box.v.px(12)
                }
                ThemedTextArea {
                    id: feedback
                    objectName: "queueReviewFeedback"
                    width: parent.width
                    implicitHeight: box.v.px(64)
                    radius: 8
                    placeholderText: qsTr("Feedback for the worker, to send it back…")
                    onTextChanged: if (!text.trim()) box.fromLead = false
                }

                Item {
                    width: parent.width
                    height: Math.max(actions.height, details.height)
                    Flow {
                        id: actions
                        width: parent.width - details.width - box.v.px(12)
                        spacing: box.v.px(8)
                        // The filled button is the one the reviewer recommends.
                        QueueButton { objectName: "queueReviewAccept"; qv: box.v; text: qsTr("Accept")
                            primary: box.v.acceptRecommended(box.it); fill: box.v.verdict(box.it) ? box.v.cDone : box.v.cNeeds
                            onClicked: { const id = box.it.id; box.v.accept(id, () => { if (box.v.selected === id) box.v.closeDrawer() }) } }
                        // On a stack whose next phase is a draft: Accept alone
                        // leaves it a draft, so nothing starts.
                        QueueButton { objectName: "queueReviewAcceptNext"; qv: box.v; text: qsTr("Accept & start next")
                            readonly property var next: box.v.nextDraftAfter(box.it.id)
                            shown: next !== null
                            onClicked: { const id = box.it.id; box.v.acceptAndStartNext(id, () => { if (box.v.selected === id) box.v.closeDrawer() }) }
                            ToolTip.visible: hovered
                            ToolTip.delay: 600
                            ToolTip.text: next ? qsTr("Accept, then mark %1 ready").arg(next.label || next.title) : "" }
                        QueueButton { objectName: "queueReviewSendBack"; qv: box.v; text: qsTr("Send back")
                            primary: box.v.verdict(box.it) === "send_back"; fill: box.v.cDanger
                            onClicked: { const id = box.it.id; box.v.sendBack(id, feedback, () => { if (box.v.selected === id) box.v.closeDrawer() }) } }
                        QueueButton { objectName: "queueReviewDiff"; qv: box.v; text: qsTr("View diff")
                            shown: !!box.it.worktree
                            onClicked: box.v.openItemDiff(box.it) }
                    }
                    Link {
                        id: details
                        objectName: "queueReviewFullDetails"
                        anchors.right: parent.right
                        // Level with the first row of buttons.
                        y: (box.v.px(box.v.narrow ? 28 : 36) - height) / 2
                        text: qsTr("Full details →")
                        onTapped: box.v.fullDetails()
                    }
                }

                Text {
                    objectName: "queueReviewNotice"
                    visible: box.v.notice.length > 0
                    width: parent.width
                    wrapMode: Text.Wrap
                    text: box.v.notice
                    color: box.v.noticeIsError ? box.v.cDanger : box.v.cSub
                    font.pixelSize: box.v.px(12)
                }
            }
        }
    }
}
