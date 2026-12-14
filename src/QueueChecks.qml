import QtQuick
import QtQuick.Controls

// An item's checks (QueueDrawer.qml, QueueReviewBox.qml): each one's result,
// with what it printed when showOutput; or, with no results to list, the
// item's checks line (all pass, none in the repo, or why they failed).
Column {
    id: checksList
    property var qv
    property var item: ({})
    property var checks: []
    property bool showOutput: false
    // Why they came to what they did, and what to do next (queueexplain.h):
    // the item's checks_explain, as cortland-ctl queue why says it too. Every
    // attempt kept (queue_show's check_attempts), for Earlier attempts; and
    // whether its buttons (Recheck, Update and recheck) may act.
    property var explain: (item || {}).checks_explain || null
    property var attempts: []
    property bool actions: true
    property bool showAttempts: false
    // The headline; off where the checks' line above says it already (the review box).
    property bool showHeadline: true

    spacing: qv.px(8)

    function toneColor(t) {
        if (t === "done") return qv.cDone
        if (t === "danger") return qv.cDanger
        if (t === "needs") return qv.cNeeds
        if (t === "blocked") return qv.cBlocked
        return qv.cSub
    }
    function classColor(k) {
        if (k === "regression") return qv.cDanger
        if (k === "baseline") return qv.cNeeds
        if (k === "environment" || k === "intermittent") return qv.cBlocked
        return qv.cSub
    }
    function shortSha(s) { return String(s || "").slice(0, 12) }

    // The explanation: headline, why, time waiting apart from running, each
    // failure with its class, the attempt it's from, and the next step.
    Column {
        objectName: "queueChecksExplain"
        visible: !!checksList.explain
        width: checksList.width
        spacing: checksList.qv.px(6)
        readonly property var e: checksList.explain || ({})
        Text {
            objectName: "queueChecksHeadline"
            visible: checksList.showHeadline
            width: parent.width
            wrapMode: Text.WordWrap
            text: parent.e.headline || ""
            color: checksList.toneColor(parent.e.tone)
            font.pixelSize: checksList.qv.px(13)
            font.weight: Font.DemiBold
        }
        Text {
            objectName: "queueChecksReason"
            width: parent.width
            visible: text.length > 0
            wrapMode: Text.WordWrap
            text: parent.e.reason || ""
            color: checksList.qv.cText
            lineHeight: 1.15
            font.pixelSize: checksList.qv.px(12)
        }
        Text {
            objectName: "queueChecksTiming"
            width: parent.width
            visible: text.length > 0
            wrapMode: Text.WordWrap
            text: (parent.e.timing || {}).text || ""
            color: checksList.qv.cSub
            font.family: checksList.qv.mono
            font.pixelSize: checksList.qv.px(11)
        }
        Repeater {
            model: parent.e.failures || []
            delegate: Row {
                required property var modelData
                width: parent.width
                spacing: checksList.qv.px(8)
                Rectangle {
                    id: chip
                    anchors.top: parent.top
                    anchors.topMargin: checksList.qv.px(1)
                    width: chipText.implicitWidth + checksList.qv.px(12)
                    height: chipText.implicitHeight + checksList.qv.px(4)
                    radius: height / 2
                    color: "transparent"
                    border.width: 1
                    border.color: checksList.classColor(modelData["class"])
                    Text {
                        id: chipText
                        anchors.centerIn: parent
                        text: modelData["class"]
                        color: checksList.classColor(modelData["class"])
                        font.family: checksList.qv.mono
                        font.pixelSize: checksList.qv.px(10)
                    }
                }
                Text {
                    width: parent.width - chip.width - parent.spacing
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    text: (modelData.test ? modelData.check + ": " + modelData.test : modelData.check)
                          + " — " + (modelData.why || modelData.label || "")
                    color: checksList.qv.cText
                    font.family: checksList.qv.mono
                    font.pixelSize: checksList.qv.px(11)
                }
            }
        }
        // The attempt it's from; a tap lists every attempt kept.
        Text {
            objectName: "queueChecksAttempt"
            readonly property var a: parent.e.attempt || null
            visible: !!a
            width: parent.width
            wrapMode: Text.WordWrap
            text: !a ? "" : [qsTr("Attempt %1 of %2").arg(a.n).arg(a.of), a.outcome, a.trigger || "",
                             a.revision ? qsTr("commit %1").arg(checksList.shortSha(a.revision)) : "",
                             a.base_commit ? qsTr("base %1").arg(checksList.shortSha(a.base_commit)) : "",
                             parent.e.current === false ? qsTr("not the branch now") : ""].filter(x => x).join(" · ")
                  + (checksList.attempts.length > 1 ? "  " + (checksList.showAttempts ? qsTr("Hide earlier") : qsTr("Earlier attempts")) : "")
            color: checksList.qv.cSub
            font.pixelSize: checksList.qv.px(11)
            HoverHandler { enabled: checksList.attempts.length > 1; cursorShape: Qt.PointingHandCursor }
            TapHandler { enabled: checksList.attempts.length > 1; onTapped: checksList.showAttempts = !checksList.showAttempts }
        }
        // Every attempt kept, newest first: never rewritten, so old evidence
        // stays to look at after later ones.
        Column {
            objectName: "queueChecksAttempts"
            visible: checksList.showAttempts
            width: parent.width
            leftPadding: checksList.qv.px(10)
            spacing: checksList.qv.px(2)
            Repeater {
                model: checksList.showAttempts ? checksList.attempts.slice().reverse() : []
                delegate: Text {
                    required property var modelData
                    width: checksList.width - checksList.qv.px(10)
                    elide: Text.ElideRight
                    text: ["#" + modelData.n, String(modelData.at || "").replace("T", " ").slice(0, 19), modelData.outcome,
                           modelData.trigger || "",
                           (modelData.evidence || {}).revision ? qsTr("commit %1").arg(checksList.shortSha(modelData.evidence.revision)) : "",
                           modelData.base_commit ? qsTr("base %1").arg(checksList.shortSha(modelData.base_commit)) : "",
                           modelData.wait_ms ? qsTr("waited %1s").arg(Math.round(modelData.wait_ms / 1000)) : ""]
                          .filter(x => x).join(" · ")
                    color: checksList.qv.cSub
                    font.family: checksList.qv.mono
                    font.pixelSize: checksList.qv.px(11)
                }
            }
        }
        Text {
            objectName: "queueChecksNext"
            readonly property var n: parent.e.next || ({})
            visible: !!n.text && n.action !== "none"
            width: parent.width
            wrapMode: Text.WordWrap
            text: qsTr("Next: %1").arg(n.text || "") + (n.enabled === false && n.why_not ? " " + qsTr("Not now: %1.").arg(n.why_not) : "")
            color: n.enabled === false ? checksList.qv.cBlocked : checksList.qv.cText
            font.pixelSize: checksList.qv.px(12)
        }
        Flow {
            width: parent.width
            spacing: checksList.qv.px(8)
            visible: checksList.actions && (updateButton.shown || recheckButton.shown)
            readonly property var e: parent.e
            QueueButton {
                id: updateButton
                objectName: "queueChecksUpdate"
                qv: checksList.qv
                size: 32
                readonly property var u: parent.e.update || ({})
                shown: !!u.offered
                enabled: u.enabled !== false
                primary: (parent.e.next || {}).action === "update_recheck"
                text: u.label || qsTr("Update and recheck")
                onClicked: checksList.qv.act("queue_update_base", checksList.item.id,
                                             { expect_head: u.expect_head, expect_onto: u.expect_onto },
                                             () => checksList.qv.say(qsTr("Updated %1 onto %2; its checks run again.")
                                                                     .arg(checksList.item.id).arg(u.branch), false))
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: u.enabled === false ? (u.why_not || "")
                    : qsTr("Rebase its commits from %1 onto %2 %3, then run every check again. Stops with nothing changed on a conflict, or if either moved.")
                      .arg(checksList.shortSha(u.from)).arg(u.branch || "").arg(checksList.shortSha(u.onto))
            }
            QueueButton {
                id: recheckButton
                objectName: "queueChecksRecheck"
                qv: checksList.qv
                size: 32
                readonly property var r: parent.e.recheck || ({})
                shown: !!r.safe && (parent.e.status !== "pass" || parent.e.current === false)
                primary: (parent.e.next || {}).action === "recheck"
                text: qsTr("Recheck")
                onClicked: checksList.qv.act("queue_recheck", checksList.item.id, {},
                                             () => checksList.qv.say(qsTr("%1's checks run again.").arg(checksList.item.id), false))
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Run every check again on the worktree as it is. Only a full pass clears a failure.")
            }
        }
    }

    Repeater {
        model: checksList.checks
        delegate: Column {
            required property var modelData
            readonly property bool passed: modelData.state === "passed"
            // Gave up waiting for a lock: the checkout was busy, not the change wrong.
            readonly property bool busy: modelData.state === "wait_timed_out"
            width: checksList.width
            spacing: 4
            Row {
                width: parent.width
                spacing: checksList.qv.px(10)
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    width: checksList.qv.px(7); height: width; radius: width / 2
                    color: passed ? checksList.qv.cDone : busy ? appTheme.warning : checksList.qv.cDanger
                }
                Text {
                    width: parent.width - checksList.qv.px(60)
                    elide: Text.ElideRight
                    text: modelData.name || ""
                    color: checksList.qv.cText
                    font.family: checksList.qv.mono
                    font.pixelSize: checksList.qv.px(12)
                }
                Text {
                    text: passed ? qsTr("pass") : busy ? qsTr("lock busy") : qsTr("fail")
                    color: passed ? checksList.qv.cDone : busy ? appTheme.warning : checksList.qv.cDanger
                    font.family: checksList.qv.mono
                    font.pixelSize: checksList.qv.px(12)
                }
            }
            // How long it waited for a lock apart from running, or why it gave up.
            Text {
                visible: text.length > 0
                width: parent.width
                leftPadding: checksList.qv.px(17)
                wrapMode: Text.WordWrap
                text: modelData.reason || ""
                color: checksList.qv.cSub
                font.family: checksList.qv.mono
                font.pixelSize: checksList.qv.px(11)
            }
            Rectangle {
                visible: checksList.showOutput && (modelData.output_tail || "").length > 0
                width: parent.width
                height: visible ? outText.implicitHeight + 16 : 0
                radius: 8
                color: appTheme.background
                TextEdit {
                    id: outText
                    x: 8; y: 8
                    width: parent.width - 16
                    readOnly: true
                    selectByMouse: true
                    wrapMode: TextEdit.WrapAnywhere
                    text: (modelData.output_tail || "").trim()
                    color: checksList.qv.cSub
                    font.family: checksList.qv.mono
                    font.pixelSize: checksList.qv.px(11)
                }
            }
        }
    }
    Text {
        visible: checksList.checks.length === 0 && !checksList.explain
        width: parent.width
        wrapMode: Text.WordWrap
        text: checksList.qv.checksLine(checksList.item)
        color: (checksList.item || {}).checks === "fail" ? checksList.qv.cDanger : checksList.qv.cSub
        font.family: checksList.qv.mono
        font.pixelSize: checksList.qv.px(12)
    }
}
