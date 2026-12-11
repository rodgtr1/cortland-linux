import QtQuick
import QtQuick.Controls

// The proof card (proofcard.h), over the tabs in the main area. A "Proof
// ready" row in the Agents panel opens it, and so does a proof line. Top to
// bottom: the summary, the verdict (checks and the risky change alarm), each
// part asked for beside its proof ("No proof" when there is none; a command
// Cortland ran with its exit status and output; screenshots Cortland took
// of the site, to flip through, captioned), then Merge it (Accept for a
// queue item), Send it back with a note, and Try it (the site, started in
// the agent's checkout, in the person's browser; it stops when the card
// closes). Escape or ✕ closes it.
Rectangle {
    id: view
    color: appTheme.background

    signal closed()

    readonly property color good: appTheme.dark ? appTheme.success : Qt.darker(appTheme.success, 1.45)
    readonly property color bad: appTheme.dark ? appTheme.error : Qt.darker(appTheme.error, 1.45)
    readonly property color warn: appTheme.dark ? appTheme.warning : Qt.darker(appTheme.warning, 1.45)
    function toneColor(tone) {
        return tone === "good" ? good : tone === "bad" ? bad : tone === "warn" ? warn : appTheme.subtext0
    }

    function close() {
        sendBackBox.visible = false
        note.text = ""
        proofCard.close()
        closed()
    }

    onVisibleChanged: if (visible) {
        sendBackBox.visible = false
        note.text = ""
        flick.contentY = 0
        forceActiveFocus()
    }
    Keys.onEscapePressed: view.close()
    // Taps on the card don't fall through to the pane under it.
    TapHandler { onTapped: view.forceActiveFocus() }

    // A button as on ApprovalCard.
    component CardButton: Rectangle {
        id: btn
        property string label
        property bool primary: false
        property string tip: ""
        signal clicked()
        implicitWidth: btnText.implicitWidth + 22
        implicitHeight: 30
        radius: Math.min(4, appTheme.radius)
        opacity: enabled ? 1 : 0.5
        color: primary ? appTheme.accent : btnHover.hovered && enabled ? Qt.lighter(appTheme.surface, 1.3) : appTheme.surface
        Text {
            id: btnText
            anchors.centerIn: parent
            text: btn.label
            color: btn.primary ? appTheme.accentForeground : appTheme.foreground
            font.pixelSize: 13
            font.weight: btn.primary ? Font.DemiBold : Font.Normal
        }
        HoverHandler { id: btnHover; cursorShape: btn.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor }
        TapHandler { enabled: btn.enabled; onTapped: btn.clicked() }
        ToolTip.visible: btnHover.hovered && tip.length > 0
        ToolTip.delay: 500
        ToolTip.text: tip
    }

    // The bar: what this is, whose, and ✕.
    Rectangle {
        id: bar
        width: parent.width
        height: 34
        color: appTheme.mantle
        Text {
            anchors.left: parent.left
            anchors.leftMargin: 14
            anchors.right: closeButton.left
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            text: proofCard.agent.length > 0 ? qsTr("%1 · %2").arg(proofCard.title).arg(proofCard.agent) : proofCard.title
            textFormat: Text.PlainText
            color: appTheme.accent
            font.pixelSize: 12
            font.weight: Font.DemiBold
            elide: Text.ElideRight
            HoverHandler { id: whyHover }
            ToolTip.visible: whyHover.hovered && proofCard.why.length > 0
            ToolTip.delay: 500
            ToolTip.text: qsTr("A card because %1").arg(proofCard.why)
        }
        Text {
            id: closeButton
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            text: "✕"
            color: closeHover.hovered ? appTheme.foreground : appTheme.overlay0
            font.pixelSize: 14
            HoverHandler { id: closeHover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: view.close() }
            ToolTip.visible: closeHover.hovered
            ToolTip.delay: 500
            ToolTip.text: qsTr("Close (Esc)")
        }
    }

    Flickable {
        id: flick
        anchors.top: bar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        contentHeight: page.height + 48
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {}

        Column {
            id: page
            x: Math.max(16, (flick.width - width) / 2)
            y: 24
            width: Math.min(760, flick.width - 32)
            spacing: 14

            // Title: the summary.
            Text {
                objectName: "proofSummary"
                width: page.width
                text: proofCard.proofSent ? proofCard.summary : qsTr("No proof sent")
                textFormat: Text.PlainText
                color: proofCard.proofSent ? appTheme.foreground : view.bad
                font.pixelSize: 22
                font.weight: Font.DemiBold
                wrapMode: Text.Wrap
            }

            // The verdict: checks, the alarm, unproven parts.
            Column {
                width: page.width
                spacing: 4
                Text {
                    objectName: "proofVerdict"
                    width: page.width
                    text: proofCard.verdict
                    textFormat: Text.PlainText
                    color: view.toneColor(proofCard.tone)
                    font.pixelSize: 14
                    font.weight: Font.Medium
                    wrapMode: Text.Wrap
                }
                Text {
                    visible: proofCard.risk.length > 0
                    width: page.width
                    text: "⚠ " + proofCard.risk
                    textFormat: Text.PlainText
                    color: view.warn
                    font.pixelSize: 12
                    font.underline: riskHover.hovered
                    elide: Text.ElideRight
                    HoverHandler { id: riskHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: win.showRisks(proofCard.paneId, proofCard.agent) }
                }
            }

            Text {
                visible: proofCard.stale
                width: page.width
                text: qsTr("This proof is out of date: the agent has started again, or its session closed. Merge it and Send it back are off.")
                color: view.warn
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }

            Rectangle { width: page.width; height: 1; color: appTheme.surface0 }

            // The checklist: each part asked for, beside its proof.
            Text {
                text: qsTr("What was asked").toLocaleUpperCase(Qt.locale())
                color: appTheme.overlay0
                font.pixelSize: 11
                font.weight: Font.DemiBold
            }
            Text {
                visible: proofCard.parts.length === 0
                width: page.width
                text: proofCard.proofSent ? qsTr("The agent listed no parts.")
                                          : qsTr("The agent sent no proof, so there's no checklist. Send it back to ask for one.")
                color: appTheme.subtext0
                font.pixelSize: 13
                wrapMode: Text.Wrap
            }
            Column {
                width: page.width
                spacing: 8
                Repeater {
                    model: proofCard.parts
                    delegate: Rectangle {
                        id: partRow
                        required property var modelData
                        objectName: "proofPart"
                        width: page.width
                        height: partColumn.height + 18
                        radius: Math.min(6, appTheme.radius)
                        color: appTheme.mantle
                        border.width: 1
                        border.color: modelData.proved || pending ? appTheme.surface0 : Qt.alpha(appTheme.error, 0.6)
                        readonly property bool command: (modelData.run || "").length > 0
                        readonly property bool shooting: (modelData.steps || []).length > 0
                        readonly property bool pending: (command || shooting) && (modelData.ranState === "running" || modelData.ranState === "waiting")
                        Text {
                            id: mark
                            x: 12
                            y: 9
                            text: partRow.modelData.proved ? "✓" : partRow.pending ? "…" : "✗"
                            color: partRow.modelData.proved ? view.good : partRow.pending ? appTheme.subtext0 : view.bad
                            font.pixelSize: 15
                            font.weight: Font.Bold
                        }
                        Column {
                            id: partColumn
                            x: 36
                            y: 9
                            width: partRow.width - x - 12
                            spacing: 3
                            Item {
                                width: partColumn.width
                                height: Math.max(asked.implicitHeight, kind.height)
                                Text {
                                    id: asked
                                    width: parent.width - kind.width - 8
                                    text: partRow.modelData.asked
                                    textFormat: Text.PlainText
                                    color: appTheme.foreground
                                    font.pixelSize: 14
                                    font.weight: Font.Medium
                                    wrapMode: Text.Wrap
                                }
                                // Its kind, as a quiet chip.
                                Rectangle {
                                    id: kind
                                    visible: partRow.modelData.proved
                                    anchors.right: parent.right
                                    width: visible ? kindText.implicitWidth + 14 : 0
                                    height: kindText.implicitHeight + 4
                                    radius: height / 2
                                    color: appTheme.surface0
                                    Text {
                                        id: kindText
                                        anchors.centerIn: parent
                                        text: partRow.modelData.kind
                                        color: appTheme.subtext0
                                        font.pixelSize: 11
                                    }
                                }
                            }
                            Text {
                                objectName: partRow.command || partRow.shooting ? "commandNote"
                                                            : partRow.modelData.proved ? "proofText" : "noProof"
                                visible: !(partRow.command || partRow.shooting) || text.length > 0
                                width: partColumn.width
                                text: partRow.modelData.proof
                                textFormat: Text.PlainText
                                color: partRow.modelData.proved || partRow.command || partRow.shooting ? appTheme.subtext0 : view.bad
                                font.pixelSize: 13
                                font.weight: partRow.modelData.proved || partRow.command || partRow.shooting ? Font.Normal : Font.DemiBold
                                font.family: partRow.modelData.proved && partRow.modelData.kind === "command" ? "monospace" : Qt.application.font.family
                                wrapMode: Text.Wrap
                            }
                            // A command Cortland ran: the command, how it
                            // ended, and its output, the first lines of it
                            // until Show all.
                            Column {
                                id: detail
                                objectName: "partDetail"
                                visible: partRow.command
                                width: partColumn.width
                                spacing: 4
                                topPadding: 2
                                property bool expanded: false
                                readonly property int foldAt: 20
                                readonly property var outputLines: (partRow.modelData.output || "").split("\n")
                                readonly property bool foldable: outputLines.length > foldAt + 2
                                Rectangle {
                                    width: parent.width
                                    height: commandText.implicitHeight + 10
                                    radius: Math.min(4, appTheme.radius)
                                    color: appTheme.crust
                                    Text {
                                        id: commandText
                                        objectName: "commandText"
                                        x: 8
                                        y: 5
                                        width: parent.width - 16
                                        text: "$ " + (partRow.modelData.run || "")
                                        textFormat: Text.PlainText
                                        color: appTheme.foreground
                                        font.family: "monospace"
                                        font.pixelSize: 12
                                        wrapMode: Text.WrapAnywhere
                                    }
                                }
                                Text {
                                    objectName: "commandStatus"
                                    width: parent.width
                                    text: partRow.modelData.ranState === "passed" ? qsTr("Passed · %1").arg(partRow.modelData.status)
                                        : partRow.modelData.ranState === "waiting" ? qsTr("Waiting for the checks")
                                        : partRow.pending ? qsTr("Running…")
                                        : partRow.modelData.ranState === "failed" || partRow.modelData.ranState === "timedOut"
                                          ? qsTr("Failed · %1").arg(partRow.modelData.status)
                                          : (partRow.modelData.status || "").charAt(0).toUpperCase() + (partRow.modelData.status || "").slice(1)
                                    textFormat: Text.PlainText
                                    color: partRow.modelData.proved ? view.good : partRow.pending ? appTheme.subtext0 : view.bad
                                    font.pixelSize: 12
                                    font.weight: Font.Medium
                                    wrapMode: Text.Wrap
                                }
                                Rectangle {
                                    visible: (partRow.modelData.output || "").length > 0
                                    width: parent.width
                                    height: outputText.implicitHeight + 10
                                    radius: Math.min(4, appTheme.radius)
                                    color: appTheme.crust
                                    Text {
                                        id: outputText
                                        objectName: "commandOutput"
                                        x: 8
                                        y: 5
                                        width: parent.width - 16
                                        text: detail.foldable && !detail.expanded
                                              ? detail.outputLines.slice(0, detail.foldAt).join("\n")
                                              : (partRow.modelData.output || "")
                                        textFormat: Text.PlainText
                                        color: appTheme.subtext0
                                        font.family: "monospace"
                                        font.pixelSize: 12
                                        wrapMode: Text.WrapAnywhere
                                    }
                                }
                                Text {
                                    objectName: "showAll"
                                    visible: detail.foldable
                                    text: detail.expanded ? qsTr("Show less")
                                                          : qsTr("Show all (%1 lines)").arg(detail.outputLines.length)
                                    color: appTheme.accent
                                    font.pixelSize: 12
                                    font.underline: showAllHover.hovered
                                    HoverHandler { id: showAllHover; cursorShape: Qt.PointingHandCursor }
                                    TapHandler { onTapped: detail.expanded = !detail.expanded }
                                }
                            }
                            // Screenshots Cortland took of the site: the
                            // steps, how they went, and the pictures to flip
                            // through, each with its caption. A failed part
                            // opens on the page as it was when it failed.
                            Column {
                                id: shotsBox
                                objectName: "partShots"
                                visible: partRow.shooting
                                width: partColumn.width
                                spacing: 6
                                topPadding: 2
                                property int index: -1
                                readonly property var list: partRow.modelData.shots || []
                                readonly property int current: list.length === 0 ? -1
                                    : index < 0 ? (partRow.modelData.ranState === "failed" ? list.length - 1 : 0)
                                    : Math.min(index, list.length - 1)
                                readonly property var shown: current >= 0 ? list[current] : null
                                onListChanged: index = -1
                                Text {
                                    objectName: "shotStatus"
                                    width: parent.width
                                    text: partRow.modelData.proved ? qsTr("Passed · %1").arg(partRow.modelData.status)
                                        : partRow.pending ? qsTr("Taking screenshots…")
                                        // No step failed: opening the site or the final screenshot did.
                                        : partRow.modelData.ranState === "failed" ? (!(partRow.modelData.failedStep >= 0 && partRow.modelData.failedStep < (partRow.modelData.steps || []).length) ? qsTr("Failed")
                                            : qsTr("Failed · step %1").arg(partRow.modelData.failedStep + 1))
                                        : qsTr("No screenshots")
                                    textFormat: Text.PlainText
                                    color: partRow.modelData.proved ? view.good : partRow.pending ? appTheme.subtext0 : view.bad
                                    font.pixelSize: 12
                                    font.weight: Font.Medium
                                    wrapMode: Text.Wrap
                                }
                                Text {
                                    objectName: "shotError"
                                    visible: (partRow.modelData.error || "").length > 0
                                    width: parent.width
                                    text: (partRow.modelData.error || "").charAt(0).toUpperCase() + (partRow.modelData.error || "").slice(1)
                                    textFormat: Text.PlainText
                                    color: view.bad
                                    font.pixelSize: 12
                                    wrapMode: Text.Wrap
                                }
                                Rectangle {
                                    width: parent.width
                                    height: stepsText.implicitHeight + 10
                                    radius: Math.min(4, appTheme.radius)
                                    color: appTheme.crust
                                    Text {
                                        id: stepsText
                                        objectName: "shotSteps"
                                        x: 8
                                        y: 5
                                        width: parent.width - 16
                                        text: (partRow.modelData.steps || []).map(function(step, i) {
                                            return (i === partRow.modelData.failedStep ? "✗ " : (i + 1) + ". ") + step
                                        }).join("\n")
                                        textFormat: Text.PlainText
                                        color: appTheme.subtext0
                                        font.family: "monospace"
                                        font.pixelSize: 12
                                        wrapMode: Text.WrapAnywhere
                                    }
                                }
                                Rectangle {
                                    visible: shotsBox.shown !== null
                                    width: parent.width
                                    // A screenshot gone from disk has no size: room for its note.
                                    height: shotMissing.visible ? shotMissing.implicitHeight + 24 : shotImage.height + 2
                                    radius: Math.min(4, appTheme.radius)
                                    color: appTheme.crust
                                    border.width: 1
                                    border.color: shotsBox.shown && shotsBox.shown.failure ? Qt.alpha(appTheme.error, 0.6) : appTheme.surface0
                                    Image {
                                        id: shotImage
                                        objectName: "shotImage"
                                        x: 1
                                        y: 1
                                        width: parent.width - 2
                                        height: sourceSize.width > 0 ? width * sourceSize.height / sourceSize.width : 0
                                        source: shotsBox.shown ? shotsBox.shown.source : ""
                                        fillMode: Image.PreserveAspectFit
                                        asynchronous: true
                                        cache: false
                                        smooth: true
                                        mipmap: true
                                        HoverHandler { id: shotHover; cursorShape: Qt.PointingHandCursor }
                                        TapHandler { onTapped: if (shotsBox.shown) Qt.openUrlExternally(shotsBox.shown.source) }
                                        ToolTip.visible: shotHover.hovered
                                        ToolTip.delay: 700
                                        ToolTip.text: qsTr("Open full size")
                                    }
                                    Text {
                                        id: shotMissing
                                        objectName: "shotMissing"
                                        anchors.centerIn: parent
                                        visible: shotImage.status === Image.Error
                                        text: qsTr("The screenshot is gone from disk.")
                                        color: appTheme.subtext0
                                        font.pixelSize: 12
                                    }
                                }
                                Item {
                                    visible: shotsBox.shown !== null
                                    width: parent.width
                                    height: Math.max(caption.implicitHeight, prevShot.height)
                                    CardButton {
                                        id: prevShot
                                        objectName: "previousShot"
                                        anchors.left: parent.left
                                        visible: shotsBox.list.length > 1
                                        label: "‹"
                                        enabled: shotsBox.current > 0
                                        tip: qsTr("Previous screenshot")
                                        onClicked: shotsBox.index = shotsBox.current - 1
                                    }
                                    Text {
                                        id: caption
                                        objectName: "shotCaption"
                                        anchors.left: prevShot.visible ? prevShot.right : parent.left
                                        anchors.leftMargin: prevShot.visible ? 10 : 0
                                        anchors.right: nextShot.visible ? nextShot.left : parent.right
                                        anchors.rightMargin: nextShot.visible ? 10 : 0
                                        anchors.verticalCenter: parent.verticalCenter
                                        text: !shotsBox.shown ? ""
                                            : shotsBox.list.length > 1 ? qsTr("%1 · %2 of %3").arg(shotsBox.shown.label).arg(shotsBox.current + 1).arg(shotsBox.list.length)
                                            : shotsBox.shown.label
                                        textFormat: Text.PlainText
                                        color: shotsBox.shown && shotsBox.shown.failure ? view.bad : appTheme.foreground
                                        font.pixelSize: 13
                                        horizontalAlignment: Text.AlignHCenter
                                        wrapMode: Text.Wrap
                                    }
                                    CardButton {
                                        id: nextShot
                                        objectName: "nextShot"
                                        anchors.right: parent.right
                                        visible: shotsBox.list.length > 1
                                        label: "›"
                                        enabled: shotsBox.current < shotsBox.list.length - 1
                                        tip: qsTr("Next screenshot")
                                        onClicked: shotsBox.index = shotsBox.current + 1
                                    }
                                }
                                Text {
                                    objectName: "pageErrors"
                                    visible: (partRow.modelData.output || "").length > 0
                                    width: parent.width
                                    text: partRow.modelData.output || ""
                                    textFormat: Text.PlainText
                                    color: view.warn
                                    font.family: "monospace"
                                    font.pixelSize: 11
                                    wrapMode: Text.WrapAnywhere
                                }
                            }
                        }
                    }
                }
            }

            Rectangle { width: page.width; height: 1; color: appTheme.surface0 }

            // The actions.
            Row {
                spacing: 8
                CardButton {
                    objectName: "mergeButton"
                    label: proofCard.mergeLabel
                    primary: true
                    enabled: !proofCard.stale && !proofCard.busy && proofCard.mergeWay !== "none"
                    tip: proofCard.mergeHint
                    onClicked: proofCard.merge()
                }
                CardButton {
                    objectName: "tryButton"
                    visible: proofCard.trySet
                    label: proofCard.tryState === "starting" ? qsTr("Starting the site…")
                         : proofCard.tryState === "running" ? qsTr("Open the site again") : qsTr("Try it")
                    enabled: proofCard.canTry
                    tip: proofCard.tryHint
                    onClicked: proofCard.tryIt()
                }
                CardButton {
                    objectName: "sendBackButton"
                    label: qsTr("Send it back")
                    enabled: proofCard.canSendBack
                    onClicked: {
                        sendBackBox.visible = !sendBackBox.visible
                        if (sendBackBox.visible) note.forceActiveFocus()
                    }
                }
            }
            Text {
                width: page.width
                text: proofCard.mergeHint
                color: appTheme.overlay0
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
            Text {
                objectName: "tryHint"
                visible: proofCard.trySet
                width: page.width
                text: proofCard.tryHint
                textFormat: Text.PlainText
                color: appTheme.overlay0
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }

            Column {
                id: sendBackBox
                visible: false
                width: page.width
                spacing: 8
                ThemedTextArea {
                    id: note
                    width: page.width
                    implicitHeight: 110
                    placeholderText: proofCard.unproven > 0
                                     ? qsTr("What to fix. The parts with no proof go with your note.")
                                     : qsTr("What to fix.")
                }
                Row {
                    spacing: 8
                    CardButton {
                        label: qsTr("Send")
                        primary: true
                        enabled: note.text.trim().length > 0 && proofCard.canSendBack
                        onClicked: if (proofCard.sendBack(note.text)) {
                            note.text = ""
                            sendBackBox.visible = false
                        }
                    }
                    CardButton {
                        label: qsTr("Cancel")
                        onClicked: sendBackBox.visible = false
                    }
                }
            }

            Text {
                objectName: "proofMessage"
                visible: proofCard.message.length > 0
                width: page.width
                text: proofCard.message
                textFormat: Text.PlainText
                color: proofCard.messageKind === "error" ? view.bad : proofCard.messageKind === "ok" ? view.good : appTheme.subtext0
                font.pixelSize: 13
                font.weight: Font.Medium
                wrapMode: Text.Wrap
            }
        }
    }
}
