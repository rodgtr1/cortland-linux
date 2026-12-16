import QtQuick
import QtQuick.Controls

// Landed work (docs/queue.md, "Landed work"): whether every accepted revision
// in the whole queue, or one stack, reached origin's default branch. It only
// runs when asked, reads only, and has nothing that pushes or merges: what's
// next is the person's. cortlandd decides and words it (queueaudit.h); what it
// found holds for the commit it names, so once the queue changed or the
// evidence is old it says so and no longer reads as all clear.
Column {
    id: box
    property var qv
    property var model
    // The stack it's about; "" for the whole queue.
    property string scope: ""
    property bool choosing: false
    property bool busy: false
    property string error: ""
    property var result: null
    property string resultRevision: ""
    property bool aged: false
    property bool showAll: false
    property int asked: 0
    readonly property bool outdated: !!result && (aged || resultRevision !== model.revision)
    readonly property var r: result || ({})
    // Every stack in the queue, finished ones too.
    readonly property var stacks: qv.tracks.map(t => ({ id: t.stack, title: t.title }))
        .concat(qv.past.filter(p => p.kind === "stack").map(p => ({ id: p.id, title: p.title })))
        .filter((s, i, all) => all.findIndex(o => o.id === s.id) === i)
    readonly property string scopeTitle: {
        for (const s of stacks) if (s.id === scope) return s.title || s.id
        return scope || qsTr("Whole queue")
    }
    // What went wrong first; what landed or was left out only when asked for.
    readonly property var rows: {
        const a = r.accepted || []
        const of = s => a.filter(x => x.status === s)
        const part = (title, list, tone, key) => list.length
            ? [{ title: title + " (" + list.length + ")", lines: list.map(x => ({ id: x.id || "", text: x[key || "line"] })), tone: tone }] : []
        let out = [].concat(
            part(qsTr("Not landed"), of("absent"), "blocked"),
            part(qsTr("Not found, no PR recorded"), of("no_record"), "blocked"),
            part(qsTr("Can't be verified"), of("unverifiable"), "blocked"),
            part(qsTr("Unknown"), of("unknown"), "blocked"),
            part(qsTr("Records missing"), r.gaps || [], "blocked", "text"),
            part(qsTr("Unresolved"), r.unresolved || [], "needs"))
        if (showAll) out = out.concat(
            part(qsTr("Landed"), of("landed"), "sub"),
            part(qsTr("Left out"), r.excluded || [], "sub"),
            part(qsTr("PRs (having a commit isn't landing it)"), r.prs || [], "sub"),
            part(qsTr("No PR recorded"), r.missing_prs || [], "sub"))
        return out
    }
    readonly property int hidden: (r.accepted || []).filter(x => x.status === "landed").length
                                  + (r.excluded || []).length + (r.prs || []).length + (r.missing_prs || []).length

    function reset() { ++asked; busy = false; error = ""; result = null; showAll = false; aged = false }
    function run() {
        if (busy) return
        reset()
        busy = true
        const mine = asked, revision = model.revision
        const req = { action: "queue_audit" }
        if (scope) req.id = scope
        model.request(req, (ok, res) => {
            if (mine !== asked) return  // another scope or repository since
            busy = false
            if (!ok) { error = String(res || qsTr("The audit didn't run.")); return }
            result = res
            resultRevision = revision
            age.restart()
        })
    }
    onScopeChanged: reset()
    Connections {
        target: box.model
        property string root: ""
        function onChanged() {
            if (root === box.model.root) return
            root = box.model.root
            box.scope = ""
            box.choosing = false
            box.reset()
        }
    }
    // As long as cortlandd counts an answer of origin's as fresh.
    Timer { id: age; interval: 120000; onTriggered: box.aged = true }

    visible: qv.hasRoot && (qv.hasItems || qv.past.length > 0)
    width: parent ? parent.width : 0
    spacing: qv.px(8)

    component Line: Text {
        width: box.width
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        color: box.qv.cSub
        font.pixelSize: box.qv.px(12)
    }

    Text {
        text: qsTr("Landed work")
        color: box.qv.cSub
        font.pixelSize: box.qv.px(12)
        font.weight: Font.DemiBold
        font.letterSpacing: box.qv.px(12) * 0.08
        font.capitalization: Font.AllUppercase
    }
    Flow {
        width: parent.width
        spacing: box.qv.px(8)
        QueueButton {
            objectName: "queueAuditRun"
            qv: box.qv
            size: 32
            pending: box.busy
            reserveText: qsTr("Verify landed work")
            text: box.busy ? qsTr("Verifying…") : box.result ? qsTr("Verify again") : reserveText
            onClicked: box.run()
            ToolTip.visible: hovered
            ToolTip.delay: 600
            ToolTip.text: qsTr("Look for every accepted commit in origin's default branch as it is now, dismissed and past work too. Asks origin and GitHub; fetches, pushes and merges nothing.")
        }
        QueueButton {
            objectName: "queueAuditScope"
            qv: box.qv
            size: 32
            visible: box.stacks.length > 0
            width: Math.min(Math.ceil(implicitWidth), box.width)
            clip: implicitWidth > box.width
            text: box.scopeTitle + (box.choosing ? " ▴" : " ▾")
            onClicked: box.choosing = !box.choosing
        }
    }
    Flow {
        width: parent.width
        spacing: box.qv.px(6)
        visible: box.choosing
        Repeater {
            model: box.choosing ? [{ id: "", title: qsTr("Whole queue") }].concat(box.stacks) : []
            delegate: QueueButton {
                required property var modelData
                objectName: "queueAuditScope:" + modelData.id
                qv: box.qv
                size: 24
                width: Math.min(Math.ceil(implicitWidth), box.width)
                clip: implicitWidth > box.width
                primary: modelData.id === box.scope
                fill: box.qv.cRunning
                text: modelData.title || modelData.id
                onClicked: { box.scope = modelData.id; box.choosing = false }  // last: it takes this button away
            }
        }
    }
    Line {
        objectName: "queueAuditError"
        visible: text.length > 0
        text: box.error
        color: box.qv.cDanger
    }
    Line {
        objectName: "queueAuditHeadline"
        visible: !!box.result
        text: box.r.headline || ""
        color: box.outdated ? box.qv.cSub : box.qv.toneOf(box.r.tone)
        font.pixelSize: box.qv.px(13)
        font.weight: Font.Medium
    }
    Line {
        objectName: "queueAuditOutdated"
        visible: box.outdated
        text: box.aged ? qsTr("That was over 2 minutes ago, so it may not hold now: verify again.")
                       : qsTr("The queue changed since, so this may not hold now: verify again.")
        color: box.qv.cBlocked
    }
    Line {
        objectName: "queueAuditTarget"
        visible: !!box.result && !!(box.r.target || {}).commit
        text: box.result ? qsTr("origin's %1 at %2").arg(box.r.target.branch).arg(box.r.target.commit || "") : ""
        font.family: box.qv.mono
        font.pixelSize: box.qv.px(11)
    }
    Repeater {
        model: box.rows
        delegate: Column {
            id: part
            required property var modelData
            width: box.width
            spacing: box.qv.px(3)
            topPadding: box.qv.px(4)
            Line { text: part.modelData.title; color: box.qv.cText; font.weight: Font.Medium }
            Repeater {
                model: part.modelData.lines
                delegate: Line {
                    required property var modelData
                    objectName: "queueAuditLine:" + modelData.id
                    text: "• " + modelData.text
                    color: part.modelData.tone === "sub" ? box.qv.cSub : box.qv.toneOf(part.modelData.tone)
                }
            }
        }
    }
    Column {
        width: parent.width
        visible: (box.r.next || []).length > 0
        spacing: box.qv.px(4)
        topPadding: box.qv.px(4)
        Line { text: qsTr("Next, yours to do"); color: box.qv.cText; font.weight: Font.Medium }
        Repeater {
            model: box.r.next || []
            delegate: Column {
                id: todo
                required property var modelData
                required property int index
                width: box.width
                spacing: box.qv.px(2)
                Line {
                    objectName: "queueAuditNext:" + todo.index
                    text: (todo.index + 1) + ". " + todo.modelData.text
                    color: box.qv.cText
                }
                Line {
                    visible: text.length > 0
                    text: todo.modelData.command || ""
                    font.family: box.qv.mono
                    font.pixelSize: box.qv.px(11)
                }
                QueueButton {
                    qv: box.qv
                    size: 24
                    visible: /^https:\/\//.test(todo.modelData.url || "")
                    text: qsTr("View PR")
                    onClicked: Qt.openUrlExternally(todo.modelData.url)
                }
            }
        }
    }
    QueueButton {
        objectName: "queueAuditAll"
        qv: box.qv
        size: 24
        visible: !!box.result && box.hidden > 0
        text: box.showAll ? qsTr("Hide what landed, PRs and left out") : qsTr("Show what landed, PRs and left out")
        onClicked: box.showAll = !box.showAll
    }
    Line {
        visible: !!box.result
        text: box.r.note || ""
        color: box.qv.cMuted
        font.pixelSize: box.qv.px(11)
    }
}
