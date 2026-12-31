import QtQuick

// What you're asked of an item in review that's yours to decide
// (queueverification.h's reviewAsk), first on its card, in the review box and
// in the drawer: a question, what to do, the worker's pictures (the drawer's
// thumbnails, elsewhere how many), why it's you, and the whole review behind
// a link. What's cut short always has that link.
Rectangle {
    id: asking
    property var qv
    property var ask: null        // null: nothing is asked
    property string openKey       // whether the review is open, in the view's openTexts
    property bool compact: false
    property var pictures: null   // the drawer's: shown here; null: only counted
    signal picturesTapped()

    readonly property var a: ask || ({})
    readonly property bool opened: qv.isTextOpen(openKey)
    function named(part) { return objectName ? objectName + part : "" }

    visible: !!ask
    implicitHeight: col.implicitHeight + 2 * col.y
    radius: qv.px(10)
    color: Qt.rgba(qv.cNeeds.r, qv.cNeeds.g, qv.cNeeds.b, 0.12)
    border.width: 1
    border.color: Qt.rgba(qv.cNeeds.r, qv.cNeeds.g, qv.cNeeds.b, 0.55)

    component Line: Text {
        width: parent.width
        visible: text.length > 0
        textFormat: Text.PlainText
        color: asking.qv.cText
        wrapMode: Text.Wrap
        lineHeight: 1.15
        font.pixelSize: asking.qv.px(13)
    }

    Column {
        id: col
        x: asking.qv.px(asking.compact ? 10 : 12)
        y: asking.qv.px(asking.compact ? 8 : 10)
        width: parent.width - 2 * x
        spacing: asking.qv.px(asking.compact ? 6 : 8)
        Line {
            objectName: asking.named("Headline")
            text: asking.a.headline || ""
            color: asking.qv.cNeeds
            font.pixelSize: asking.qv.px(asking.compact ? 14 : 15)
            font.weight: Font.DemiBold
        }
        Line { objectName: asking.named("Todo"); text: asking.a.todo || "" }
        // The reviewer's own words, when it leaves the call to you.
        Line {
            id: said
            objectName: asking.named("Said")
            text: !asking.a.said ? "" : asking.opened ? asking.a.full : asking.a.said
            maximumLineCount: asking.opened ? 100000 : asking.compact ? 4 : 8
            elide: Text.ElideRight
        }
        QueueThumbs {
            objectName: asking.named("Pictures")
            width: parent.width
            qv: asking.qv
            pictures: asking.pictures || []
        }
        QueueTextLink {
            objectName: asking.named("PictureCount")
            visible: !asking.pictures && (asking.a.pictures || 0) > 0
            qv: asking.qv
            text: asking.a.pictures === 1 ? qsTr("1 picture to look at") : qsTr("%1 pictures to look at").arg(asking.a.pictures || 0)
            onTapped: asking.picturesTapped()
        }
        Line { objectName: asking.named("Why"); text: asking.a.why || "" }
        Line {
            objectName: asking.named("Full")
            text: asking.opened && !asking.a.said ? asking.a.full || "" : ""
        }
        QueueTextLink {
            objectName: asking.named("More")
            visible: !!asking.a.full && (asking.opened || !asking.a.said || said.truncated || asking.a.said !== asking.a.full)
            qv: asking.qv
            text: asking.opened ? qsTr("Show less") : asking.a.more || ""
            onTapped: asking.qv.setTextOpen(asking.openKey, !asking.opened)
        }
    }
}
