import QtQuick
import QtQuick.Controls

// The proof card (proofcard.h), over the tabs in the main area. A "Proof
// ready" row in the Agents panel opens it, and so does a proof line. Top to
// bottom: the summary, the verdict (checks, the risky change alarm, how each
// part was judged), what the person asked for when the request had a
// checklist (each item verified, shown only weakly, or missing) or a note
// that coverage is unknown, then each part the agent listed: its judgment
// as a chip (verified, seen not checked, the agent's word, not proved,
// failed, couldn't run), the agent's own words, what Cortland ran (a command
// with its exit status and output; screenshots of the site, to flip
// through, captioned) and each expected result it checked (the passed ones
// folded when the command's output is right below). Then the raw material:
// links to the proof as sent and each part's whole output. Then Merge it (not there
// when there's nothing to merge), Send it back with a note, and Try it (the site, started in the agent's
// checkout, in the person's browser; it stops when the card closes). Escape
// or ✕ closes it, and so does going to a tab or pane (Main.qml's
// leaveProof). Each part can be marked fine or not fine, with a note of its
// own, and those go with Send it back. A note and marks not sent yet are kept
// with their card (ProofCard::draft, ProofCard::marks) and are back when the
// card is opened again; Cancel discards them.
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
    // A part's judgment (proof::Evidence): its colour and mark.
    function evidenceColor(e) {
        return e === "verified" ? good : e === "failed" || e === "unverified" || e === "blocked" ? bad
             : e === "pending" ? appTheme.subtext0 : warn
    }
    function evidenceMark(e) {
        return e === "verified" ? "✓" : e === "pending" ? "…" : e === "observed" || e === "reported" ? "~" : "✗"
    }
    function assertionMark(state, counts) {
        return state === "held" ? (counts ? "✓" : "~") : state === "failed" ? "✗"
             : state === "pending" ? "…" : state === "unknown" ? "?" : "–"
    }
    function assertionColor(state, counts) {
        return state === "held" ? (counts ? good : warn) : state === "failed" ? bad
             : state === "unknown" ? warn : appTheme.subtext0
    }

    function close() {
        proofCard.close()
        closed()
    }

    onVisibleChanged: if (visible) forceActiveFocus()
    // Another agent's card, or the same one opened again: its own unsent note.
    readonly property string shownPane: proofCard.paneId
    onShownPaneChanged: {
        note.text = proofCard.draft
        sendBackBox.visible = proofCard.draft.length > 0 || view.anyMarked
        flick.contentY = 0
    }
    readonly property bool anyMarked: proofCard.partsFine + proofCard.partsNotFine > 0

    // The parts, and their rows. The rows are made again only for another
    // proof: news about this one (its checks, its results) changes what they
    // show, and leaves the note being typed on one alone.
    property var parts: []
    property int partsSerial: -1
    function showParts() {
        if (proofCard.proofSerial === partsSerial && proofCard.parts.length === partRows.model) {
            parts = proofCard.parts
            return
        }
        partRows.model = 0
        partsSerial = proofCard.proofSerial
        parts = proofCard.parts
        partRows.model = parts.length
    }
    Component.onCompleted: showParts()

    Connections {
        target: proofCard
        function onChanged() { view.showParts() }
        // Sent, though marks made since are kept, or the other way round.
        function onDraftChanged() { if (proofCard.shown && note.text !== proofCard.draft) note.text = proofCard.draft }
        function onSentBack() {
            note.text = proofCard.draft
            sendBackBox.visible = false
        }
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
        // Takes the tap, so the card's own handler doesn't take the focus back
        // from the note that Send it back opens.
        TapHandler {
            enabled: btn.enabled
            gesturePolicy: TapHandler.ReleaseWithinBounds
            onTapped: btn.clicked()
        }
        ToolTip.visible: btnHover.hovered && tip.length > 0
        ToolTip.delay: 500
        ToolTip.text: tip
    }

    // Fine or Not fine, on a part: filled in its colour when it's the mark.
    component MarkButton: Rectangle {
        id: markBtn
        property string label
        property color tint
        property bool chosen: false
        signal clicked()
        implicitWidth: markText.implicitWidth + 18
        implicitHeight: 26
        radius: Math.min(4, appTheme.radius)
        opacity: enabled ? 1 : 0.5
        color: chosen ? Qt.alpha(tint, 0.16) : markHover.hovered && enabled ? appTheme.surface : "transparent"
        border.width: 1
        border.color: chosen ? tint : appTheme.surface0
        Text {
            id: markText
            anchors.centerIn: parent
            text: markBtn.label
            color: markBtn.chosen ? markBtn.tint : appTheme.subtext0
            font.pixelSize: 12
            font.weight: markBtn.chosen ? Font.DemiBold : Font.Normal
        }
        HoverHandler { id: markHover; cursorShape: markBtn.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor }
        TapHandler {
            enabled: markBtn.enabled
            gesturePolicy: TapHandler.ReleaseWithinBounds
            onTapped: markBtn.clicked()
        }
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
                objectName: "closedNote"
                visible: proofCard.closed && !proofCard.stale
                width: page.width
                text: qsTr("Its pane has closed: this is the proof it left, kept until you dismiss it. Send it back and Try it are off.")
                color: appTheme.subtext0
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }

            Text {
                visible: proofCard.stale
                width: page.width
                text: proofCard.canMerge
                      ? qsTr("This proof is out of date: the agent has started again, or its session closed. Merge it and Send it back are off.")
                      : qsTr("This proof is out of date: the agent has started again, or its session closed. Send it back is off.")
                color: view.warn
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }

            Rectangle { width: page.width; height: 1; color: appTheme.surface0 }

            // What the person asked for, from the request (not the agent's
            // list): each item, and whether a verified part shows it.
            Text {
                text: qsTr("What was asked").toLocaleUpperCase(Qt.locale())
                color: appTheme.overlay0
                font.pixelSize: 11
                font.weight: Font.DemiBold
            }
            Text {
                objectName: "proofCoverageUnknown"
                visible: proofCard.asked.length === 0
                width: page.width
                text: qsTr("Coverage unknown: the request has no single checklist, so Cortland can't tell whether a part was left out. Compare the parts below with what you asked.")
                color: appTheme.subtext0
                font.pixelSize: 13
                wrapMode: Text.Wrap
            }
            Text {
                visible: proofCard.asked.length > 0
                width: page.width
                text: proofCard.askedFrom === "part" ? qsTr("From the worker's part of the task.")
                      : proofCard.askedFrom === "both" ? qsTr("From your request and the worker's part of the task.")
                                                       : qsTr("From your request.")
                color: appTheme.overlay0
                font.pixelSize: 12
            }
            Column {
                visible: proofCard.asked.length > 0
                width: page.width
                spacing: 4
                Repeater {
                    model: proofCard.asked
                    delegate: Item {
                        required property var modelData
                        objectName: "proofAsked"
                        width: page.width
                        height: Math.max(askedMark.implicitHeight, askedText.implicitHeight)
                        readonly property color tint: modelData.state === "verified" ? view.good
                                                    : modelData.state === "missing" ? view.bad : view.warn
                        Text {
                            id: askedMark
                            text: modelData.state === "verified" ? "✓" : modelData.state === "missing" ? "✗" : "~"
                            color: parent.tint
                            font.pixelSize: 14
                            font.weight: Font.Bold
                        }
                        Text {
                            id: askedText
                            objectName: "proofAskedText"
                            x: 24
                            width: parent.width - x
                            text: modelData.asked + "  ·  " + (modelData.state === "verified" ? qsTr("verified")
                                                            : modelData.state === "missing" ? qsTr("no part shows it")
                                                            : qsTr("shown, not verified"))
                            textFormat: Text.PlainText
                            color: modelData.state === "missing" ? view.bad : appTheme.foreground
                            font.pixelSize: 13
                            wrapMode: Text.Wrap
                        }
                    }
                }
            }

            // The checklist: each part the agent listed, with where its
            // proof comes from, what Cortland ran, and the judgment.
            Text {
                text: qsTr("What the agent showed").toLocaleUpperCase(Qt.locale())
                color: appTheme.overlay0
                font.pixelSize: 11
                font.weight: Font.DemiBold
            }
            // No screenshots because the project isn't set up for them.
            Column {
                objectName: "proofNoSite"
                visible: proofCard.noSiteText.length > 0
                width: page.width
                spacing: 2
                Text {
                    objectName: "proofNoSiteText"
                    width: parent.width
                    text: proofCard.noSiteText
                    textFormat: Text.PlainText
                    color: appTheme.subtext0
                    font.pixelSize: 13
                    wrapMode: Text.Wrap
                }
                Text {
                    width: parent.width
                    text: proofCard.noSiteHint
                    textFormat: Text.PlainText
                    color: appTheme.overlay0
                    font.pixelSize: 12
                    wrapMode: Text.Wrap
                }
            }
            Text {
                visible: view.parts.length === 0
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
                    id: partRows
                    model: 0
                    delegate: Rectangle {
                        id: partRow
                        required property int index
                        readonly property var modelData: view.parts[index]
                        readonly property var said: proofCard.marks[index] || ({ mark: "", note: "" })
                        objectName: "proofPart"
                        width: page.width
                        height: partColumn.height + 18
                        radius: Math.min(6, appTheme.radius)
                        color: appTheme.mantle
                        border.width: 1
                        border.color: modelData.proved || pending ? appTheme.surface0
                                    : modelData.evidence === "observed" || modelData.evidence === "reported" ? Qt.alpha(appTheme.warning, 0.6)
                                    : Qt.alpha(appTheme.error, 0.6)
                        readonly property bool command: (modelData.run || "").length > 0
                        readonly property bool shooting: (modelData.steps || []).length > 0
                        readonly property bool pending: (command || shooting) && (modelData.ranState === "running" || modelData.ranState === "waiting")
                        Text {
                            id: mark
                            x: 12
                            y: 9
                            text: view.evidenceMark(partRow.modelData.evidence)
                            color: view.evidenceColor(partRow.modelData.evidence)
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
                                    objectName: "proofPartAsked"
                                    width: parent.width - kind.width - 8
                                    // Its number is how Send it back names it.
                                    text: qsTr("%1. %2").arg(partRow.index + 1).arg(partRow.modelData.asked)
                                    textFormat: Text.PlainText
                                    color: appTheme.foreground
                                    font.pixelSize: 14
                                    font.weight: Font.Medium
                                    wrapMode: Text.Wrap
                                }
                                // The judgment, as a chip: its kind and how it was judged.
                                Rectangle {
                                    id: kind
                                    objectName: "proofEvidence"
                                    anchors.right: parent.right
                                    width: kindText.implicitWidth + 14
                                    height: kindText.implicitHeight + 4
                                    radius: height / 2
                                    color: Qt.alpha(view.evidenceColor(partRow.modelData.evidence), 0.16)
                                    Text {
                                        id: kindText
                                        anchors.centerIn: parent
                                        text: qsTr("%1 · %2").arg(partRow.modelData.kind).arg(partRow.modelData.evidenceText)
                                        color: view.evidenceColor(partRow.modelData.evidence)
                                        font.pixelSize: 11
                                        font.weight: Font.Medium
                                    }
                                }
                            }
                            // Where it comes from: the agent's own words.
                            Text {
                                objectName: partRow.command || partRow.shooting ? "commandNote"
                                                            : partRow.modelData.evidence === "unverified" ? "noProof" : "proofText"
                                visible: !(partRow.command || partRow.shooting) || (partRow.modelData.claim || "").length > 0
                                width: partColumn.width
                                text: partRow.modelData.evidence === "unverified" ? partRow.modelData.proof
                                                                                  : qsTr("The agent says: %1").arg(partRow.modelData.proof)
                                textFormat: Text.PlainText
                                color: partRow.modelData.evidence === "unverified" ? view.bad : appTheme.subtext0
                                font.pixelSize: 13
                                font.weight: partRow.modelData.evidence === "unverified" ? Font.DemiBold : Font.Normal
                                wrapMode: Text.Wrap
                            }
                            // What Cortland checked: each expected result and how it
                            // went. Passed ones fold into one line when the output
                            // is right below; any other is always shown in full.
                            Column {
                                id: assertionsBox
                                objectName: "proofAssertions"
                                property bool expanded: false
                                readonly property int folded: (partRow.modelData.assertions || []).filter(function(a) { return a.folds }).length
                                visible: (partRow.modelData.assertions || []).length > 0
                                width: partColumn.width
                                spacing: 2
                                Repeater {
                                    model: partRow.modelData.assertions || []
                                    delegate: Text {
                                        required property var modelData
                                        objectName: "proofAssertion"
                                        visible: !modelData.folds || assertionsBox.expanded
                                        width: partColumn.width
                                        text: view.assertionMark(modelData.state, modelData.counts) + " " + qsTr("Expected: %1").arg(modelData.what)
                                              + ((modelData.why || "").length > 0 ? " — " + modelData.why : "")
                                        textFormat: Text.PlainText
                                        color: view.assertionColor(modelData.state, modelData.counts)
                                        font.pixelSize: 12
                                        wrapMode: Text.Wrap
                                    }
                                }
                                Row {
                                    objectName: "proofAssertionsFold"
                                    visible: assertionsBox.folded > 0
                                    spacing: 8
                                    Text {
                                        objectName: "proofAssertionsPassed"
                                        visible: !assertionsBox.expanded
                                        text: assertionsBox.folded === 1 ? qsTr("✓ 1 expected result passed")
                                                                         : qsTr("✓ %1 expected results passed").arg(assertionsBox.folded)
                                        color: view.good
                                        font.pixelSize: 12
                                    }
                                    Text {
                                        objectName: "showPassed"
                                        text: assertionsBox.expanded ? qsTr("Hide passed") : qsTr("Show")
                                        color: appTheme.accent
                                        font.pixelSize: 12
                                        font.underline: showPassedHover.hovered
                                        HoverHandler { id: showPassedHover; cursorShape: Qt.PointingHandCursor }
                                        TapHandler { onTapped: assertionsBox.expanded = !assertionsBox.expanded }
                                    }
                                }
                            }
                            // Ran, but nothing to check it against.
                            Text {
                                objectName: "proofNotChecked"
                                visible: partRow.modelData.evidence === "observed" && (partRow.modelData.assertions || []).length === 0
                                width: partColumn.width
                                text: partRow.shooting ? qsTr("No expect step: the screenshots show the page, but nothing on it was checked.")
                                                       : qsTr("No expect: it ran, but its output wasn't checked against anything.")
                                color: view.warn
                                font.pixelSize: 12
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
                                    text: partRow.modelData.ranState === "passed" ? qsTr("Ran · %1").arg(partRow.modelData.status)
                                        : partRow.modelData.ranState === "waiting" ? qsTr("Waiting for the checks")
                                        : partRow.pending ? qsTr("Running…")
                                        : partRow.modelData.ranState === "failed" || partRow.modelData.ranState === "timedOut"
                                          ? qsTr("Ran · %1").arg(partRow.modelData.status)
                                          : (partRow.modelData.status || "").charAt(0).toUpperCase() + (partRow.modelData.status || "").slice(1)
                                    textFormat: Text.PlainText
                                    color: view.evidenceColor(partRow.modelData.evidence)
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
                                    text: partRow.modelData.ranState === "passed" ? qsTr("Every step ran · %1").arg(partRow.modelData.status)
                                        : partRow.pending ? qsTr("Taking screenshots…")
                                        // No step failed: opening the site or the final screenshot did.
                                        : partRow.modelData.ranState === "failed" ? (!(partRow.modelData.failedStep >= 0 && partRow.modelData.failedStep < (partRow.modelData.steps || []).length) ? qsTr("Failed")
                                            : qsTr("Failed · step %1").arg(partRow.modelData.failedStep + 1))
                                        : qsTr("No screenshots")
                                    textFormat: Text.PlainText
                                    color: view.evidenceColor(partRow.modelData.evidence)
                                    font.pixelSize: 12
                                    font.weight: Font.Medium
                                    wrapMode: Text.Wrap
                                }
                                Text {
                                    objectName: "shotError"
                                    // A failed expect above already says it.
                                    visible: (partRow.modelData.error || "").length > 0
                                             && !(partRow.modelData.assertions || []).some(function(a) { return a.state === "failed" })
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
                            // What the person says about it, for Send it back.
                            Item {
                                objectName: "partMarks"
                                visible: proofCard.canMark || partRow.said.mark.length > 0
                                enabled: proofCard.canMark
                                width: partColumn.width
                                height: 36
                                MarkButton {
                                    id: fineButton
                                    objectName: "partFine"
                                    anchors.bottom: parent.bottom
                                    label: qsTr("Fine")
                                    tint: view.good
                                    chosen: partRow.said.mark === "fine"
                                    onClicked: proofCard.markPart(partRow.index, chosen ? "" : "fine")
                                }
                                MarkButton {
                                    id: notFineButton
                                    objectName: "partNotFine"
                                    anchors.bottom: parent.bottom
                                    anchors.left: fineButton.right
                                    anchors.leftMargin: 6
                                    label: qsTr("Not fine")
                                    tint: view.bad
                                    chosen: partRow.said.mark === "notFine"
                                    onClicked: {
                                        proofCard.markPart(partRow.index, chosen ? "" : "notFine")
                                        if (chosen) partNote.forceActiveFocus()
                                    }
                                }
                                ThemedTextField {
                                    id: partNote
                                    objectName: "partNote"
                                    readonly property string saved: partRow.said.note
                                    visible: partRow.said.mark.length > 0
                                    anchors.bottom: parent.bottom
                                    anchors.left: notFineButton.right
                                    anchors.leftMargin: 8
                                    anchors.right: parent.right
                                    implicitHeight: 26
                                    font.pixelSize: 12
                                    placeholderText: partRow.said.mark === "notFine" ? qsTr("What's wrong with it (optional)")
                                                                                     : qsTr("A note on it (optional)")
                                    onSavedChanged: if (text !== saved) text = saved
                                    Component.onCompleted: text = saved
                                    onTextEdited: proofCard.setPartNote(partRow.index, text)
                                }
                            }
                        }
                    }
                }
            }

            // What it was made from, to read in full: a line per file.
            Column {
                objectName: "proofFiles"
                visible: proofCard.files.length > 0
                width: page.width
                spacing: 4
                Text {
                    text: qsTr("The raw material").toLocaleUpperCase(Qt.locale())
                    color: appTheme.overlay0
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    bottomPadding: 2
                }
                Repeater {
                    model: proofCard.files
                    delegate: Item {
                        id: fileRow
                        required property var modelData
                        objectName: "proofFile"
                        width: page.width
                        height: fileLabel.implicitHeight
                        Text {
                            id: fileLabel
                            objectName: "proofFileLabel"
                            width: Math.min(implicitWidth, parent.width * 0.5)
                            text: fileRow.modelData.label
                            textFormat: Text.PlainText
                            color: fileRow.modelData.exists ? appTheme.accent : appTheme.subtext0
                            font.pixelSize: 12
                            font.underline: fileHover.hovered && fileRow.modelData.exists
                            elide: Text.ElideRight
                            HoverHandler {
                                id: fileHover
                                cursorShape: fileRow.modelData.exists ? Qt.PointingHandCursor : Qt.ArrowCursor
                            }
                            TapHandler {
                                enabled: fileRow.modelData.exists
                                onTapped: proofCard.openFile(fileRow.modelData.path)
                            }
                            ToolTip.visible: fileHover.hovered
                            ToolTip.delay: 500
                            ToolTip.text: fileRow.modelData.label + "\n" + fileRow.modelData.path
                        }
                        Text {
                            objectName: "proofFilePath"
                            anchors.left: fileLabel.right
                            anchors.leftMargin: 10
                            anchors.right: parent.right
                            anchors.baseline: fileLabel.baseline
                            text: fileRow.modelData.exists ? fileRow.modelData.path : qsTr("not on disk")
                            textFormat: Text.PlainText
                            color: appTheme.overlay0
                            font.pixelSize: 11
                            elide: Text.ElideMiddle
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
                    visible: proofCard.canMerge
                    label: proofCard.mergeLabel
                    primary: true
                    enabled: !proofCard.stale && !proofCard.busy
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
                    objectName: "againButton"
                    visible: proofCard.againSet
                    label: proofCard.runningAgain ? qsTr("Running…") : qsTr("Run again")
                    enabled: proofCard.canRunAgain
                    tip: qsTr("Runs this proof's commands and screenshots again, in the agent's checkout as it is now")
                    onClicked: proofCard.runAgain()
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
                CardButton {
                    objectName: "dismissKeptButton"
                    visible: proofCard.closed
                    label: qsTr("Dismiss")
                    tip: qsTr("Removes this kept proof from the Agents panel")
                    onClicked: {
                        const id = proofCard.keptId
                        view.close()
                        automation.dismissKeptProof(id)
                    }
                }
            }
            Text {
                objectName: "mergeHint"
                visible: proofCard.canMerge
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
                    objectName: "sendBackNote"
                    onTextChanged: if (proofCard.shown) proofCard.draft = text
                    width: page.width
                    implicitHeight: 110
                    placeholderText: proofCard.unproven > 0
                                     ? qsTr("What to fix. The parts that aren't verified, and anything asked for and left out, go with your note.")
                                     : qsTr("What to fix.")
                }
                Text {
                    objectName: "marksSummary"
                    visible: view.anyMarked
                    width: page.width
                    text: proofCard.partsNotFine === 0 && note.text.trim().length === 0
                          ? qsTr("You've only marked parts fine. Add a note, or mark a part not fine, to send it back.")
                          : qsTr("Goes with your marks: %1 not fine, %2 fine.").arg(proofCard.partsNotFine).arg(proofCard.partsFine)
                    color: appTheme.subtext0
                    font.pixelSize: 12
                    wrapMode: Text.Wrap
                }
                Row {
                    spacing: 8
                    CardButton {
                        objectName: "sendNoteButton"
                        label: qsTr("Send")
                        primary: true
                        enabled: (note.text.trim().length > 0 || proofCard.partsNotFine > 0) && proofCard.canSendBack
                        // The note and marks go once they're sent (sentBack);
                        // if they couldn't be they stay, to send again.
                        onClicked: proofCard.sendBack(note.text)
                    }
                    CardButton {
                        objectName: "cancelNoteButton"
                        label: qsTr("Cancel")
                        onClicked: {
                            proofCard.discardDraft()
                            sendBackBox.visible = false
                        }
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
