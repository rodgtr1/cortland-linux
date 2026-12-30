import QtQuick
import QtQuick.Controls

// Change lead… (docs/queue.md, "Change the lead"): the agent panes that may
// lead (not a task's worker or reviewer), and None (questions are yours). The
// QueueView has one, for its Lead lines and the drawer's ⋯ menus.
Popup {
    id: picker
    objectName: "queueLeadPicker"

    // The QueueView.
    property var qv
    // {id (an item or a stack), stack?, lead?}
    property var target: ({})
    property var panes: []
    property bool loaded: false
    property int asks: 0

    // Under `anchor`, or over it where that would run off the view.
    property rect at: Qt.rect(0, 0, 0, 0)
    x: Math.max(qv.px(8), Math.min(at.x, qv.frame.width - width - qv.px(8)))
    y: at.y + at.height + height <= qv.frame.height ? at.y + at.height : Math.max(0, at.y - height)

    function openFor(what, anchor) {
        const p = anchor.mapToItem(qv.frame, 0, 0)
        at = Qt.rect(p.x, p.y, anchor.width, anchor.height)
        target = what
        panes = []
        loaded = false
        const ask = ++asks
        open()
        qv.model.request({ action: "queue_lead_panes", id: what.id }, (ok, res) => {
            if (ask !== picker.asks) return
            loaded = true
            if (!ok) { qv.say(String(res), true); return }
            panes = res.panes || []
        })
    }
    function choose(pane, label) {
        close()
        const id = target.id
        qv.act("queue_set_lead", id, { pane: pane }, (res) => {
            const asked = (res.asked || []).length
            qv.say(pane === "none"
                   ? qsTr("%1 has no lead now: its questions come to you.").arg(res.stack || id)
                   : asked > 0 ? qsTr("%1 now leads %2, and has its waiting question.").arg(label).arg(res.stack || id)
                               : qsTr("%1 now leads %2.").arg(label).arg(res.stack || id), false)
        })
    }

    width: Math.min(picker.qv.frame.width - picker.qv.px(32), picker.qv.px(320))
    padding: picker.qv.px(8)
    modal: false
    focus: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    background: Rectangle {
        color: appTheme.surface
        radius: Math.min(6, appTheme.radius)
        border.color: appTheme.surface0
    }
    contentItem: Column {
        spacing: picker.qv.px(2)
        Text {
            width: parent.width
            wrapMode: Text.WordWrap
            text: picker.target.stack ? qsTr("Lead of its stack: its unfinished items' questions go to it first")
                                      : qsTr("Lead: its worker's questions go to it first")
            color: picker.qv.cSub
            font.pixelSize: picker.qv.px(12)
            bottomPadding: picker.qv.px(4)
        }
        Text {
            visible: picker.panes.length === 0
            width: parent.width
            wrapMode: Text.WordWrap
            text: picker.loaded ? qsTr("No other agent's pane is open.") : qsTr("Looking for agent panes\u2026")
            color: picker.qv.cMuted
            font.pixelSize: picker.qv.px(12)
        }
        Repeater {
            model: picker.panes.concat([{ pane: "none", label: qsTr("None"), tab: qsTr("its questions come to you") }])
            delegate: Rectangle {
                required property var modelData
                readonly property bool current: (picker.target.lead || "none") === modelData.pane
                objectName: "queueLeadChoice"
                width: parent.width
                height: picker.qv.px(30)
                radius: Math.min(4, appTheme.radius)
                color: choiceArea.containsMouse ? picker.qv.cLine : "transparent"
                Text {
                    anchors.fill: parent
                    anchors.leftMargin: picker.qv.px(6)
                    anchors.rightMargin: picker.qv.px(6)
                    verticalAlignment: Text.AlignVCenter
                    elide: Text.ElideRight
                    textFormat: Text.PlainText
                    text: (parent.current ? "\u2713 " : "") + modelData.label
                          + (modelData.tab ? " \u00b7 " + modelData.tab : "")
                    color: parent.current ? picker.qv.cSub : picker.qv.cText
                    font.pixelSize: picker.qv.px(13)
                }
                MouseArea {
                    id: choiceArea
                    anchors.fill: parent
                    hoverEnabled: true
                    enabled: !parent.current
                    cursorShape: Qt.PointingHandCursor
                    onClicked: picker.choose(modelData.pane, modelData.label)
                }
            }
        }
    }
}
