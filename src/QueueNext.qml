import QtQuick

// Where a stack's (or loose item's) accepted work stands, and its one next
// step (docs/queue.md, "The next step"): the Needs you card and the item
// drawer show it the same way, from queuenext.h's nextStep. The PR it's
// about (a tap opens it) and where it goes, a headline in its tone, why,
// what remains (each phase or fix not on the PR or merged), and why no
// update is offered when none is. After a preview (Preview update), what
// it found. The action's button is the caller's.
Column {
    id: box
    property var qv
    property string unit
    property var next: null
    readonly property var n: next || ({})
    readonly property var pr: n.pr || null
    spacing: qv.px(4)

    Text {
        objectName: "queueNextPr:" + box.unit
        width: parent.width
        visible: !!box.pr
        text: box.pr ? [box.pr.label, box.pr.branch || "", box.n.onto ? qsTr("onto %1").arg(box.n.onto) : ""]
                       .filter(x => x).join(" · ") : ""
        color: box.qv.cText
        elide: Text.ElideMiddle
        font.pixelSize: box.qv.px(12)
        font.underline: hover.hovered
        HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: Qt.openUrlExternally(box.pr.url) }
    }
    Text {
        objectName: "queueNextHeadline:" + box.unit
        width: parent.width
        text: box.n.headline || ""
        color: box.qv.toneOf(box.n.tone)
        wrapMode: Text.WordWrap
        font.pixelSize: box.qv.px(12)
        font.weight: Font.Medium
    }
    Text {
        objectName: "queueNextWhy:" + box.unit
        width: parent.width
        visible: text.length > 0
        text: box.n.reason || ""
        color: box.qv.cSub
        wrapMode: Text.WordWrap
        font.pixelSize: box.qv.px(12)
    }
    Repeater {
        model: box.n.remains || []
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
        objectName: "queueNextNote:" + box.unit
        width: parent.width
        visible: text.length > 0
        text: box.qv.confirmPush && box.qv.confirmPush.stack === box.unit ? box.qv.confirmPush.note : (box.n.note || "")
        color: box.qv.cBlocked
        wrapMode: Text.WordWrap
        font.pixelSize: box.qv.px(12)
    }
}
