import QtQuick

// One group of "How this was verified" (queueverification.h's `groups`): what
// Cortland ran, the reviewer, or what the worker reported. A line each, with
// links to what it's about; the drawer puts that right under it, as content.
// What the worker and the reviewer say they ran are lines in theirs, and what
// they say they didn't show is a group of its own.
Column {
    id: group
    property var qv
    property string by           // cortland | reviewer | worker | not_shown
    property var verification: ({})
    property var opened: []      // what's open, so its link hides it
    default property alias content: body.data
    signal asked(string what)    // checks | review | evidence | report
    signal fileAsked(string name)  // a line's own file, in the evidence folder

    readonly property var lines: {
        for (const g of ((verification || {}).groups || [])) if (g.by === by) return g.lines || []
        return []
    }
    function settle() { body.forceLayout(); group.forceLayout() }
    function glyph(mark) { return mark === "ok" ? "✓" : mark === "bad" ? "✕" : mark === "ask" ? "?" : "•" }
    function tone(mark) { return mark === "ok" ? qv.cDone : mark === "bad" ? qv.cDanger : mark === "ask" ? qv.cNeeds : qv.cSub }
    function linkText(what) {
        if (what === "file") return qsTr("Open")
        if (opened.indexOf(what) >= 0)
            return what === "checks" ? qsTr("Hide output") : what === "review" ? qsTr("Hide review")
                 : what === "report" ? qsTr("Hide report") : qsTr("Hide files")
        return what === "checks" ? qsTr("Output") : what === "review" ? qsTr("Read review")
             : what === "report" ? qsTr("Read report") : qsTr("Files")
    }

    visible: lines.length > 0
    width: parent ? parent.width : 0
    spacing: qv.px(4)
    Text {
        text: group.by === "cortland" ? qsTr("Cortland ran") : group.by === "reviewer" ? qsTr("Reviewer")
            : group.by === "not_shown" ? qsTr("Not shown") : qsTr("Worker reported")
        color: group.qv.cSub
        font.pixelSize: group.qv.px(12)
        font.weight: Font.DemiBold
    }
    Repeater {
        model: group.lines
        delegate: Item {
            id: line
            required property var modelData
            required property int index
            // The links beside the text, or under it when both don't fit.
            readonly property real room: width - said.x
            readonly property bool below: links.width > 0 && said.implicitWidth + group.qv.px(12) + links.width > room
            width: group.width
            height: below ? links.y + links.height : Math.max(said.height, links.height)
            Text {
                text: group.glyph(line.modelData.mark)
                color: group.tone(line.modelData.mark)
                font.pixelSize: group.qv.px(13)
                font.weight: Font.DemiBold
            }
            Text {
                id: said
                objectName: "queueVerifiedLine:" + group.by + (line.index ? ":" + line.index : "")
                x: group.qv.px(18)
                width: line.below || links.width === 0 ? line.room : line.room - links.width - group.qv.px(12)
                text: line.modelData.text || ""
                textFormat: Text.PlainText
                color: group.qv.cText
                wrapMode: Text.Wrap
                font.pixelSize: group.qv.px(13)
            }
            Row {
                id: links
                x: line.below ? said.x : line.width - width
                y: line.below ? said.height + group.qv.px(3) : 0
                spacing: group.qv.px(12)
                Repeater {
                    model: (line.modelData.open || []).concat(line.modelData.file ? ["file"] : [])
                    delegate: Item {  // a TapHandler right on a Text in a Flickable never fires
                        id: link
                        required property var modelData
                        objectName: "queueVerifiedOpen:" + modelData + (modelData === "file" ? ":" + line.modelData.file : "")
                        width: linkLabel.implicitWidth
                        height: linkLabel.implicitHeight
                        Text {
                            id: linkLabel
                            text: group.linkText(link.modelData)
                            color: linkHover.hovered ? group.qv.cText : group.qv.cRunning
                            font.pixelSize: group.qv.px(12)
                            font.weight: Font.Medium
                        }
                        HoverHandler { id: linkHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler {
                            gesturePolicy: TapHandler.ReleaseWithinBounds
                            onPressedChanged: group.qv.press(pressed)
                            onTapped: link.modelData === "file" ? group.fileAsked(line.modelData.file) : group.asked(link.modelData)
                        }
                    }
                }
            }
        }
    }
    Column {
        id: body
        width: parent.width
        spacing: group.qv.px(8)
    }
}
