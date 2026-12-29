import QtQuick
import QtQuick.Controls

// Every repository with open work (docs/queue.md, "This repo and All"): under
// each one's name its entries, a title and one status line each, with Answer…
// or Review where it needs you, then what isn't moving yet in one line. An
// open PR is an entry too, with its card's next step and View PR. Wide
// (a pane) it's the same list with more room.
Rectangle {
    id: all
    property var host  // the QueuePanel
    // A QueueView, for its colors, scale and buttons.
    property var qv
    readonly property var overview: host.overview
    readonly property bool narrow: host.narrow
    function px(n) { return qv.px(n) }
    function toneOf(role) {
        return role === "needs" ? qv.cNeeds : role === "blocked" ? qv.cBlocked : role === "done" ? qv.cDone
             : role === "sub" ? qv.cSub : qv.cRunning
    }
    color: narrow ? appTheme.mantle : appTheme.background
    clip: true

    // As QueueView's: the press is this handler's alone, and holds refreshes.
    component Tap: TapHandler {
        gesturePolicy: TapHandler.ReleaseWithinBounds
        onPressedChanged: all.qv.press(pressed)
    }

    Flickable {
        id: flick
        objectName: "queueAllList"
        anchors.fill: parent
        contentWidth: width
        contentHeight: col.implicitHeight + 2 * col.y
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        Column {
            id: col
            x: all.px(all.narrow ? 12 : 40)
            y: all.px(all.narrow ? 12 : 32)
            width: flick.width - 2 * x
            spacing: all.px(all.narrow ? 18 : 28)

            // Wide: the title row, which the sidebar has as its own.
            Item {
                visible: !all.narrow
                width: parent.width
                height: title.implicitHeight
                Row {
                    spacing: all.px(14)
                    Text {
                        id: title
                        text: qsTr("Queue")
                        color: all.qv.cText
                        font.pixelSize: all.px(22)
                        font.weight: Font.DemiBold
                        font.letterSpacing: -0.2
                    }
                    QueueScope { panel: all.host; anchors.verticalCenter: title.verticalCenter }
                }
                Text {
                    objectName: "queueAllNeeds"
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    text: all.host.needsText
                    color: all.qv.cNeeds
                    font.pixelSize: all.px(13)
                }
            }

            Text {
                objectName: "queueAllError"
                visible: text.length > 0
                width: parent.width
                text: all.overview.error
                textFormat: Text.PlainText
                color: all.qv.cSub
                wrapMode: Text.WordWrap
                font.pixelSize: all.px(13)
            }

            Repeater {
                model: all.overview.repos
                delegate: Column {
                    id: repo
                    required property var modelData
                    readonly property string root: modelData.root
                    width: col.width
                    spacing: all.px(2)

                    Item {
                        objectName: "queueAllRepo:" + repo.root
                        width: Math.min(name.implicitWidth, parent.width)
                        height: name.implicitHeight + all.px(6)
                        Text {
                            id: name
                            width: parent.width
                            text: repo.modelData.label
                            textFormat: Text.PlainText
                            elide: Text.ElideMiddle
                            color: all.qv.cText
                            font.pixelSize: all.px(all.narrow ? 13 : 15)
                            font.weight: Font.DemiBold
                            font.underline: nameHover.hovered
                        }
                        HoverHandler { id: nameHover; cursorShape: Qt.PointingHandCursor }
                        Tap { onTapped: all.host.showRepo(repo.root) }
                        ToolTip.visible: nameHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Open this repository's queue") + "\n" + repo.root
                    }

                    Repeater {
                        model: repo.modelData.entries
                        delegate: Rectangle {
                            id: entry
                            required property var modelData
                            readonly property var e: modelData
                            // What its fix's agent is doing, as its card says.
                            readonly property var agent: all.qv.agentLine(((all.overview.fixes || {})[repo.root] || {})[e.id], e.next)
                            readonly property bool atWork: all.qv.agentAtWork(agent, e.next)
                            readonly property color tone: all.toneOf(atWork ? "running" : e.role)
                            readonly property string key: repo.root + ":" + e.id
                            readonly property real textX: all.px(24)
                            // Accepted work's, on a PR or not: its next step, and
                            // what its own repository's queue is doing about it, as
                            // its card says.
                            readonly property var next: e.next || null
                            readonly property var v: next ? all.host.openedView(repo.root) : null
                            readonly property string problem: !next ? "" : v ? v.prProblem(e.id, next)
                                : [next.problem, (next.also || {}).problem, (next.update || {}).problem].filter(x => x).join("\n")
                            // The buttons are beside the status where that leaves it
                            // enough room, else under it.
                            readonly property bool acts: next ? !!next.label : !!e.action
                            readonly property bool views: !!next && !!e.url && next.action !== "view_pr"
                            readonly property real buttonsWidth: (acts ? button.width : 0) + (views ? viewPr.width : 0)
                                                                 + (acts && views ? buttons.spacing : 0)
                            readonly property real beside: width - textX - buttonsWidth - all.px(14)
                            readonly property bool stacked: (acts || views) && beside < Math.min(status.implicitWidth, all.px(agent ? 130 : 90))
                            function open(how) {
                                // A plan's preview is in its repository's queue.
                                if (e.action === "plan") all.host.showRepo(repo.root)
                                else all.host.openItem(repo.root, e.id, how)
                            }
                            objectName: "queueAllEntry:" + key
                            width: repo.width
                            height: body.height + 2 * body.y
                            radius: all.px(8)
                            color: entryHover.hovered || (all.host.over === repo.root && all.host.view.selected === e.id)
                                   ? all.qv.cLine : "transparent"
                            HoverHandler { id: entryHover; cursorShape: Qt.PointingHandCursor }
                            Tap { onTapped: entry.open("") }
                            Text {  // a question's mark
                                visible: entry.e.action === "answer"
                                x: all.px(6)
                                width: all.px(10)
                                y: body.y + (titleText.height / titleText.lineCount - height) / 2
                                horizontalAlignment: Text.AlignHCenter
                                text: "?"
                                color: entry.tone
                                font.pixelSize: all.px(13)
                                font.weight: Font.Bold
                            }
                            Rectangle {
                                visible: entry.e.action !== "answer"
                                x: all.px(7)
                                y: body.y + (titleText.height / titleText.lineCount - height) / 2
                                width: all.px(8); height: width; radius: width / 2
                                color: entry.tone
                            }
                            Item {
                                id: body
                                x: entry.textX
                                y: all.px(5)
                                width: parent.width - x - all.px(6)
                                height: problemText.visible ? problemText.y + problemText.height : actionsEnd
                                readonly property real lowY: titleText.height + all.px(2)
                                readonly property real actionsEnd: entry.stacked ? buttons.y + buttons.height
                                    : lowY + Math.max(lines.height, buttons.visible ? buttons.height : 0)
                                Text {
                                    id: titleText
                                    objectName: "queueAllTitle:" + entry.key
                                    width: parent.width - (count.visible ? count.width + all.px(8) : 0)
                                    text: entry.e.title
                                    textFormat: Text.PlainText
                                    wrapMode: Text.Wrap
                                    maximumLineCount: 2
                                    elide: Text.ElideRight
                                    color: all.qv.cText
                                    font.pixelSize: all.px(13)
                                    HoverHandler { id: titleHover }
                                    ToolTip.visible: titleHover.hovered && (truncated || !!entry.e.stack)
                                    ToolTip.delay: 600
                                    ToolTip.text: entry.e.title + (entry.e.stack ? "\n" + qsTr("In %1").arg(entry.e.stack) : "")
                                }
                                Text {  // a stack's: "2 of 5"
                                    id: count
                                    objectName: "queueAllCount:" + entry.key
                                    visible: text.length > 0
                                    x: Math.min(titleText.contentWidth + all.px(8), parent.width - width)
                                    anchors.baseline: titleText.baseline
                                    text: entry.e.count || ""
                                    color: all.qv.cSub
                                    font.pixelSize: all.px(11)
                                }
                                Column {
                                    id: lines
                                    y: body.lowY + (buttons.visible && !entry.stacked ? Math.max(0, (buttons.height - height) / 2) : 0)
                                    width: buttons.visible && !entry.stacked ? entry.beside : parent.width
                                    Text {
                                        id: status
                                        objectName: "queueAllStatus:" + entry.key
                                        width: parent.width
                                        text: entry.e.status
                                        textFormat: Text.PlainText
                                        // Whole, for accepted work: "All checks passed" alone
                                        // isn't "GitHub blocks the merge".
                                        wrapMode: entry.next ? Text.Wrap : Text.NoWrap
                                        maximumLineCount: entry.next ? 2 : 1
                                        elide: Text.ElideRight
                                        color: entry.atWork ? all.qv.cText : entry.e.action ? entry.tone : all.qv.cSub
                                        font.pixelSize: all.px(all.narrow ? 11 : 12)
                                        HoverHandler { id: statusHover }
                                        ToolTip.visible: statusHover.hovered && (truncated || !!entry.e.tip)
                                        ToolTip.delay: 600
                                        ToolTip.text: [text, entry.e.tip || ""].filter(x => x).join("\n")
                                    }
                                    QueueAgentLine {
                                        objectName: "queueAllAgent:" + entry.key
                                        width: parent.width
                                        qv: all.qv
                                        line: entry.agent
                                        size: all.narrow ? 11 : 12
                                    }
                                    Text {  // a PR nobody can ask about now: how old that is
                                        objectName: "queueAllChecked:" + entry.key
                                        visible: text.length > 0
                                        width: parent.width
                                        text: entry.e.checked || ""
                                        elide: Text.ElideRight
                                        color: all.qv.cSub
                                        font.pixelSize: all.px(11)
                                    }
                                }
                                Flow {
                                    id: buttons
                                    visible: entry.acts || entry.views
                                    x: entry.stacked ? 0 : parent.width - width
                                    y: body.lowY + (entry.stacked ? lines.height + all.px(4) : 0)
                                    width: entry.stacked ? parent.width : entry.buttonsWidth
                                    spacing: all.px(6)
                                    QueueButton {
                                        id: button
                                        objectName: "queueAllAction:" + entry.key
                                        qv: all.qv
                                        size: 26
                                        maxWidth: body.width
                                        visible: entry.acts
                                        readonly property bool unsure: !!entry.v && entry.v.prPhase(entry.e.id) === "unsure"
                                        enabled: !entry.next || (!(entry.v && entry.v.prBusy(entry.e.id)) && (unsure || !!entry.next.enabled))
                                        // Filled for what there is to do: looking isn't.
                                        primary: !entry.next || (entry.next.action !== "view_pr" && !entry.atWork)
                                        fill: entry.next ? all.qv.cNeeds : entry.tone
                                        text: entry.next ? (entry.v ? entry.v.prLabel(entry.e.id, entry.next.label, entry.next.action) : entry.next.label || "")
                                            : entry.e.action === "answer" ? qsTr("Answer…") : qsTr("Review")
                                        onClicked: entry.next ? all.host.runPr(repo.root, entry.e.id, entry.next) : entry.open(entry.e.action)
                                    }
                                    QueueButton {
                                        id: viewPr
                                        objectName: "queueAllViewPr:" + entry.key
                                        qv: all.qv
                                        size: 26
                                        maxWidth: body.width
                                        visible: entry.views
                                        text: qsTr("View PR")
                                        onClicked: Qt.openUrlExternally(entry.e.url)
                                    }
                                }
                                Text {  // why its button did nothing
                                    id: problemText
                                    objectName: "queueAllProblem:" + entry.key
                                    visible: text.length > 0
                                    y: body.actionsEnd + all.px(4)
                                    width: parent.width
                                    text: entry.problem
                                    textFormat: Text.PlainText
                                    wrapMode: Text.Wrap
                                    color: all.qv.cDanger
                                    font.pixelSize: all.px(11)
                                }
                            }
                        }
                    }

                    // What isn't moving yet: the repository's queue has it.
                    Item {
                        objectName: "queueAllIdle:" + repo.root
                        visible: !!repo.modelData.idle
                        width: Math.min(all.px(24) + idle.implicitWidth, parent.width)
                        height: idle.implicitHeight + all.px(10)
                        Text {
                            id: idle
                            objectName: "queueAllIdleText:" + repo.root
                            x: all.px(24)
                            anchors.verticalCenter: parent.verticalCenter
                            width: parent.width - x
                            text: repo.modelData.idle || ""
                            elide: Text.ElideRight
                            color: idleHover.hovered ? all.qv.cText : all.qv.cSub
                            font.pixelSize: all.px(all.narrow ? 11 : 12)
                        }
                        HoverHandler { id: idleHover; cursorShape: Qt.PointingHandCursor }
                        Tap { onTapped: all.host.showRepo(repo.root) }
                    }
                }
            }

            // Nothing open anywhere: the ways to add work, for the focused
            // pane's repository, as its own empty queue has them.
            Column {
                objectName: "queueAllEmpty"
                visible: all.host.nothingOpen
                width: parent.width
                topPadding: all.px(28)
                spacing: all.px(14)
                Text {
                    objectName: "queueAllEmptyLine"
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    text: qsTr("Nothing is open in any repository.")
                    color: all.qv.cText
                    font.pixelSize: all.px(14)
                }
                QueueButton {
                    objectName: "queueAllPlan"
                    qv: all.qv
                    visible: all.qv.hasRoot
                    anchors.horizontalCenter: parent.horizontalCenter
                    maxWidth: parent.width
                    size: 36
                    primary: true
                    text: qsTr("Plan work with an agent")
                    onClicked: all.qv.planWithAgent()
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Opens an agent in %1, which proposes a plan you preview before anything is queued").arg(all.qv.model.repoName)
                }
                QueueButton {
                    objectName: "queueAllAdd"
                    qv: all.qv
                    visible: all.qv.hasRoot
                    anchors.horizontalCenter: parent.horizontalCenter
                    maxWidth: parent.width
                    size: 32
                    text: qsTr("+ Add item")
                    onClicked: all.qv.addItem()
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Write a spec for %1 yourself, from a template").arg(all.qv.model.repoName)
                }
                Text {
                    visible: !all.qv.hasRoot && all.qv.model.loaded
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    text: qsTr("Focus a pane in a git repository to add work to its queue.")
                    color: all.qv.cSub
                    font.pixelSize: all.px(12)
                }
            }
        }
    }
}
