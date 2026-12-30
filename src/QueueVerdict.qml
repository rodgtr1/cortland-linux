import QtQuick

// The agent review's verdict, so it can't be misread (QueueReviewBox.qml,
// QueueDrawer.qml, the Needs you cards): a strip in the verdict's colour with
// its mark and a headline, "Agent approved it" in green, "Agent says send it
// back" in red. It says what the reviewer signed off on, whoever decides next.
// Under it: what to act on (feedback, or why the call is yours), cut short;
// with `more`, a link then opens it whole.
// A blocked card's strip for the lead's proposed answer is this one too, with
// its own headline, tone and glyph instead of a verdict.
Rectangle {
    id: banner
    property var qv
    property string verdict   // accept | follow_ups | send_back | needs_you
    property string signoff   // the feedback, or why it's yours
    property bool compact: false
    property string more      // the link's text; empty: none
    property string openKey   // whether it's open, in the view's openTexts
    readonly property bool opened: more.length > 0 && qv.isTextOpen(openKey)
    property color tone: qv.verdictTone(verdict)
    property string headline: qv.verdictHeadline(verdict)
    property string glyph: qv.verdictGlyph(verdict)

    visible: headline.length > 0
    implicitHeight: col.implicitHeight + 2 * col.y
    radius: qv.px(10)
    color: Qt.rgba(tone.r, tone.g, tone.b, 0.12)
    border.width: 1
    border.color: Qt.rgba(tone.r, tone.g, tone.b, 0.55)

    Column {
        id: col
        x: banner.qv.px(banner.compact ? 10 : 12)
        y: banner.qv.px(banner.compact ? 7 : 10)
        width: parent.width - 2 * x
        spacing: banner.qv.px(6)
        Row {
            width: parent.width
            spacing: banner.qv.px(8)
            Rectangle {
                id: mark
                anchors.verticalCenter: parent.verticalCenter
                width: banner.qv.px(banner.compact ? 18 : 22); height: width; radius: width / 2
                color: banner.tone
                Text {
                    anchors.centerIn: parent
                    text: banner.glyph
                    color: banner.qv.cOnFill
                    font.pixelSize: banner.qv.px(banner.compact ? 11 : 13)
                    font.weight: Font.Bold
                }
            }
            Text {
                objectName: banner.objectName ? banner.objectName + "Headline" : ""
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - mark.width - parent.spacing
                text: banner.headline
                color: banner.tone
                wrapMode: Text.Wrap
                font.pixelSize: banner.qv.px(banner.compact ? 13 : 14)
                font.weight: Font.DemiBold
            }
        }
        Text {
            id: said
            objectName: banner.objectName ? banner.objectName + "Signoff" : ""
            visible: text.length > 0
            width: parent.width
            text: banner.signoff
            textFormat: Text.PlainText
            color: banner.qv.cText
            wrapMode: Text.Wrap
            maximumLineCount: banner.opened ? 100000 : banner.compact ? 3 : 8
            elide: Text.ElideRight
            lineHeight: 1.15
            font.pixelSize: banner.qv.px(13)
        }
        QueueTextLink {
            objectName: banner.objectName ? banner.objectName + "More" : ""
            visible: banner.more.length > 0 && banner.signoff.length > 0 && (banner.opened || said.truncated)
            qv: banner.qv
            text: banner.opened ? qsTr("Show less") : banner.more
            onTapped: banner.qv.setTextOpen(banner.openKey, !banner.opened)
        }
    }
}
