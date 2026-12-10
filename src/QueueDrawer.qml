import QtQuick
import QtQuick.Controls

// The queue's detail drawer (QueueView.qml), sliding in from the right: id
// and where, title and status, worker, branch, base and after, the worker's
// question with an answer box when blocked, the spec, the report and each
// check with its output, and the actions for the item's state (a feedback
// box for Send back).
Rectangle {
    id: drawer
    objectName: "queueDrawer"
    property var queueView
    readonly property var v: queueView
    readonly property var it: v.sel || ({})
    readonly property var d: v.detail || ({})
    readonly property string state_: it.state || ""
    // What a blocked item waits on: question, prompt, limit or sandbox.
    readonly property string blockedKind: state_ === "blocked" ? (d.blocked_kind || it.blocked_kind || "question") : ""
    // A path in a "sandbox denied: …" line, to offer to allow.
    function deniedPath() {
        const m = /(\/[^\s:'"`)]+)/.exec(it.reason || "")
        return m ? m[1] : ""
    }
    property bool showOutput: false
    property bool confirmDrop: false

    color: v.narrow ? appTheme.mantle : appTheme.mantle
    Rectangle { width: 1; height: parent.height; color: v.cLine; visible: !v.narrow }

    function focusFeedback() { Qt.callLater(() => { feedback.forceActiveFocus(); flick.contentY = Math.max(0, flick.contentHeight - flick.height) }) }
    // Focus the answer box and scroll it (and Send answer) into view, below
    // however long the question is.
    function focusAnswer() { Qt.callLater(() => { answer.forceActiveFocus(); drawer.scrollToAnswer() }) }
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
    onDChanged: if (answer.activeFocus) Qt.callLater(drawer.scrollToAnswer)

    Connections {
        target: drawer.v
        function onSelectedChanged() {
            feedback.text = ""
            answer.text = ""
            allowPath.text = ""
            drawer.showOutput = false
            drawer.confirmDrop = false
            flick.contentY = 0
        }
    }
    Timer { id: dropTimer; interval: 3000; onTriggered: drawer.confirmDrop = false }

    function afterOf() {
        const ids = it.after || []
        if (ids.length === 0) return qsTr("nothing")
        return ids.map(id => { const x = v.itemById(id); return x ? x.title : id }).join(", ")
    }
    function baseText() {
        if (it.base) return it.base
        if (state_ === "draft" || state_ === "ready") return qsTr("decided at start")
        return "—"
    }
    readonly property var checks: d.checks_results || []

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
            wrapMode: Text.WrapAnywhere
            font.family: parent.mono ? drawer.v.mono : Qt.application.font.family
            font.pixelSize: drawer.v.px(parent.mono ? 12 : 13)
        }
    }

    Flickable {
        id: flick
        anchors.fill: parent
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

        Column {
            id: col
            x: drawer.v.px(drawer.v.narrow ? 16 : 28)
            y: drawer.v.px(drawer.v.narrow ? 16 : 28)
            width: flick.width - 2 * x
            spacing: drawer.v.px(22)

            // id · where, title, status; and the close button.
            Item {
                width: parent.width
                height: Math.max(titleCol.implicitHeight, close.height)
                Column {
                    id: titleCol
                    width: parent.width - close.width - 12
                    spacing: drawer.v.px(6)
                    Text {
                        width: parent.width
                        elide: Text.ElideRight
                        text: (drawer.it.id || "") + " · " + (drawer.it.where || "")
                        color: drawer.v.cSub
                        font.family: drawer.v.mono
                        font.pixelSize: drawer.v.px(12)
                    }
                    Text {
                        width: parent.width
                        text: drawer.it.title || ""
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
                            text: drawer.it.status || ""
                            color: drawer.v.tone(drawer.it.role)
                            wrapMode: Text.WordWrap
                            font.pixelSize: drawer.v.px(13)
                        }
                    }
                }
                Rectangle {
                    id: close
                    objectName: "queueDrawerClose"
                    anchors.right: parent.right
                    width: 36; height: 36; radius: 18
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
                        onPressedChanged: if (pressed) drawer.v.activated()
                        onTapped: drawer.v.closeDrawer()
                    }
                }
            }

            Column {
                width: parent.width
                spacing: drawer.v.px(8)
                Field { label: qsTr("Worker"); value: drawer.it.worker || drawer.v.status.default_worker || "" }
                Field { label: qsTr("Branch"); value: drawer.it.branch || qsTr("made at start") }
                Field { label: qsTr("Base"); value: drawer.baseText() }
                Field { label: qsTr("After"); value: drawer.afterOf(); mono: false }
                Field {
                    visible: !!drawer.it.behind_text && drawer.it.behind > 0
                    label: qsTr("Behind"); value: drawer.it.behind_text || ""; mono: false
                }
                Field {
                    visible: (drawer.it.fixes || []).length > 0
                    label: qsTr("Fixes"); value: (drawer.it.fixes || []).join(", ")
                }
                Field {
                    visible: !!drawer.it.worktree_note
                    label: qsTr("Worktree"); value: drawer.it.worktree_note || ""; mono: false
                }
            }

            // Ready while the runner is paused: it won't start until it runs.
            // (Here too, since in the sidebar the drawer covers the header.)
            Row {
                objectName: "queueDrawerStart"
                visible: drawer.state_ === "ready" && !drawer.v.runnerOn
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
                              : drawer.blockedKind === "sandbox" ? qsTr("The sandbox denied something")
                                                                 : qsTr("The worker asks")
                        color: drawer.v.cBlocked
                        font.pixelSize: drawer.v.px(12)
                        font.weight: Font.DemiBold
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
                    Text {
                        visible: drawer.blockedKind === "prompt" || drawer.blockedKind === "limit"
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
                    QueueButton {
                        visible: drawer.blockedKind === "prompt"
                        qv: drawer.v
                        text: qsTr("Go to pane")
                        primary: true
                        fill: drawer.v.cBlocked
                        onClicked: {
                            if (!drawer.it.pane) { drawer.v.say(qsTr("The worker's pane is gone: retry instead."), true); return }
                            drawer.v.goToPane(drawer.it.pane)
                        }
                    }
                    // A sandbox denial: allow a path for this item, or run it unsandboxed.
                    Column {
                        visible: drawer.blockedKind === "sandbox"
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
                    Text {
                        visible: drawer.blockedKind !== "prompt"
                        text: drawer.blockedKind === "limit" ? qsTr("Once the limit resets, tell it to go on")
                                                             : qsTr("Your answer")
                        color: drawer.v.cSub
                        font.pixelSize: drawer.v.px(12)
                    }
                    ThemedTextArea {
                        id: answer
                        objectName: "queueAnswer"
                        visible: drawer.blockedKind !== "prompt"
                        width: parent.width
                        implicitHeight: drawer.v.px(64)
                        radius: 8
                        placeholderText: drawer.blockedKind === "limit" ? qsTr("Go on where you left off.")
                                                                        : qsTr("Type the answer the worker gets…")
                    }
                    QueueButton {
                        visible: drawer.blockedKind !== "prompt"
                        qv: drawer.v
                        text: qsTr("Send answer")
                        primary: drawer.blockedKind !== "sandbox"
                        fill: drawer.v.cBlocked
                        onClicked: {
                            const text = answer.text.trim()
                                         || (drawer.blockedKind === "limit" ? answer.placeholderText : "")
                            if (!text) { answer.forceActiveFocus(); return }
                            if (!drawer.it.pane) { drawer.v.say(qsTr("The worker's pane is gone: retry instead."), true); return }
                            drawer.v.qmMessage(drawer.it.pane, text, () => { answer.text = "" })
                        }
                    }
                }
            }

            Column {
                width: parent.width
                spacing: drawer.v.px(8)
                Heading { text: qsTr("Spec") }
                Markdown {
                    objectName: "queueSpec"
                    text: (drawer.d.spec || "").trim() || (drawer.d.id ? qsTr("(empty)") : "…")
                }
            }

            Column {
                visible: (drawer.d.report || "").length > 0
                width: parent.width
                spacing: drawer.v.px(8)
                Heading { text: qsTr("Report") }
                Markdown { objectName: "queueReport"; text: (drawer.d.report || "").trim() }
            }

            // Checks: each one's result; Check output shows what it printed.
            Column {
                visible: !!drawer.it.checks
                width: parent.width
                spacing: drawer.v.px(8)
                Heading {
                    text: qsTr("Checks") + (drawer.it.diff ? " · " + drawer.it.diff : "")
                }
                Repeater {
                    model: drawer.checks
                    delegate: Column {
                        required property var modelData
                        readonly property bool passed: modelData.state === "passed"
                        width: parent.width
                        spacing: 4
                        Row {
                            width: parent.width
                            spacing: drawer.v.px(10)
                            Rectangle {
                                anchors.verticalCenter: parent.verticalCenter
                                width: drawer.v.px(7); height: width; radius: width / 2
                                color: passed ? drawer.v.cDone : drawer.v.cDanger
                            }
                            Text {
                                width: parent.width - drawer.v.px(60)
                                elide: Text.ElideRight
                                text: modelData.name || ""
                                color: drawer.v.cText
                                font.family: drawer.v.mono
                                font.pixelSize: drawer.v.px(12)
                            }
                            Text {
                                text: passed ? qsTr("pass") : qsTr("fail")
                                color: passed ? drawer.v.cDone : drawer.v.cDanger
                                font.family: drawer.v.mono
                                font.pixelSize: drawer.v.px(12)
                            }
                        }
                        Rectangle {
                            visible: drawer.showOutput && (modelData.output_tail || "").length > 0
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
                                color: drawer.v.cSub
                                font.family: drawer.v.mono
                                font.pixelSize: drawer.v.px(11)
                            }
                        }
                    }
                }
                Text {
                    visible: drawer.checks.length === 0
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: drawer.it.checks === "none" ? qsTr("No checks in this repo.")
                          : drawer.it.checks === "pass" ? qsTr("All checks pass.")
                          : (drawer.it.checks_detail || qsTr("Checks failed."))
                    color: drawer.it.checks === "fail" ? drawer.v.cDanger : drawer.v.cSub
                    font.family: drawer.v.mono
                    font.pixelSize: drawer.v.px(12)
                }
            }

            // The actions for its state.
            Column {
                width: parent.width
                spacing: drawer.v.px(10)

                Text {
                    visible: drawer.state_ === "review"
                    text: qsTr("Feedback for the worker (Send back)")
                    color: drawer.v.cSub
                    font.pixelSize: drawer.v.px(12)
                }
                ThemedTextArea {
                    id: feedback
                    objectName: "queueFeedback"
                    visible: drawer.state_ === "review"
                    width: parent.width
                    implicitHeight: drawer.v.px(84)
                    radius: 8
                    placeholderText: qsTr("What to fix…")
                }
                Flow {
                    width: parent.width
                    spacing: drawer.v.px(8)
                    // review
                    QueueButton { qv: drawer.v; shown: drawer.state_ === "review"; text: qsTr("Accept"); primary: true
                        onClicked: drawer.v.act("queue_accept", drawer.it.id) }
                    QueueButton { qv: drawer.v; shown: drawer.state_ === "review"; text: qsTr("Send back")
                        onClicked: {
                            const text = feedback.text.trim()
                            if (!text) { drawer.v.say(qsTr("Write the feedback first."), true); feedback.forceActiveFocus(); return }
                            drawer.v.act("queue_send_back", drawer.it.id, { text: text }, () => { feedback.text = "" })
                        } }
                    QueueButton { qv: drawer.v; shown: drawer.state_ === "review" || drawer.state_ === "done"; text: qsTr("Add fix")
                        onClicked: drawer.v.addFix(drawer.it) }
                    // draft and ready
                    QueueButton { qv: drawer.v; shown: drawer.state_ === "draft"; text: qsTr("Mark ready"); primary: true
                        onClicked: drawer.v.act("queue_ready", drawer.it.id) }
                    QueueButton { qv: drawer.v; shown: drawer.state_ === "draft" || drawer.state_ === "ready"; text: qsTr("Edit spec")
                        onClicked: drawer.v.openFile(drawer.it.file) }
                    // stale
                    QueueButton { qv: drawer.v; shown: drawer.state_ === "stale"; text: qsTr("Retry"); primary: true
                        fill: drawer.v.cBlocked
                        onClicked: drawer.v.act("queue_retry", drawer.it.id) }
                    // the worker and its work
                    QueueButton { qv: drawer.v; text: qsTr("Open diff")
                        shown: !!drawer.it.worktree && ["running", "checking", "review", "blocked", "stale"].indexOf(drawer.state_) >= 0
                        onClicked: drawer.v.openDiff(drawer.it.worktree, drawer.it.base || drawer.v.model.defaultBranch) }
                    QueueButton { qv: drawer.v; text: drawer.showOutput ? qsTr("Hide check output") : qsTr("Check output")
                        shown: drawer.checks.some(c => (c.output_tail || "").length > 0)
                        onClicked: drawer.showOutput = !drawer.showOutput }
                    QueueButton { qv: drawer.v; text: qsTr("Go to pane")
                        shown: !!drawer.it.pane
                        onClicked: drawer.v.goToPane(drawer.it.pane) }
                    QueueButton { qv: drawer.v; text: qsTr("Retry")
                        shown: drawer.state_ === "review" || drawer.state_ === "blocked"
                        onClicked: drawer.v.act("queue_retry", drawer.it.id) }
                    QueueButton { qv: drawer.v; text: drawer.confirmDrop ? qsTr("Drop it") : qsTr("Drop"); danger: true
                        shown: drawer.state_ !== "done" && drawer.state_ !== "dropped" && drawer.state_ !== ""
                        onClicked: {
                            if (!drawer.confirmDrop) { drawer.confirmDrop = true; dropTimer.restart(); return }
                            drawer.confirmDrop = false
                            const id = drawer.it.id
                            drawer.v.act("queue_drop", id, {}, () => { if (drawer.v.selected === id) drawer.v.closeDrawer() })
                        } }
                }
                Text {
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
