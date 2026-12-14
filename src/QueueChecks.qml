import QtQuick

// An item's checks (QueueDrawer.qml, QueueReviewBox.qml): each one's result,
// with what it printed when showOutput; or, with no results to list, the
// item's checks line (all pass, none in the repo, or why they failed).
Column {
    id: checksList
    property var qv
    property var item: ({})
    property var checks: []
    property bool showOutput: false

    spacing: qv.px(8)

    Repeater {
        model: checksList.checks
        delegate: Column {
            required property var modelData
            readonly property bool passed: modelData.state === "passed"
            // Gave up waiting for a lock: the checkout was busy, not the change wrong.
            readonly property bool busy: modelData.state === "wait_timed_out"
            width: checksList.width
            spacing: 4
            Row {
                width: parent.width
                spacing: checksList.qv.px(10)
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    width: checksList.qv.px(7); height: width; radius: width / 2
                    color: passed ? checksList.qv.cDone : busy ? appTheme.warning : checksList.qv.cDanger
                }
                Text {
                    width: parent.width - checksList.qv.px(60)
                    elide: Text.ElideRight
                    text: modelData.name || ""
                    color: checksList.qv.cText
                    font.family: checksList.qv.mono
                    font.pixelSize: checksList.qv.px(12)
                }
                Text {
                    text: passed ? qsTr("pass") : busy ? qsTr("lock busy") : qsTr("fail")
                    color: passed ? checksList.qv.cDone : busy ? appTheme.warning : checksList.qv.cDanger
                    font.family: checksList.qv.mono
                    font.pixelSize: checksList.qv.px(12)
                }
            }
            // How long it waited for a lock apart from running, or why it gave up.
            Text {
                visible: text.length > 0
                width: parent.width
                leftPadding: checksList.qv.px(17)
                wrapMode: Text.WordWrap
                text: modelData.reason || ""
                color: checksList.qv.cSub
                font.family: checksList.qv.mono
                font.pixelSize: checksList.qv.px(11)
            }
            Rectangle {
                visible: checksList.showOutput && (modelData.output_tail || "").length > 0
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
                    color: checksList.qv.cSub
                    font.family: checksList.qv.mono
                    font.pixelSize: checksList.qv.px(11)
                }
            }
        }
    }
    Text {
        visible: checksList.checks.length === 0
        width: parent.width
        wrapMode: Text.WordWrap
        text: checksList.qv.checksLine(checksList.item)
        color: (checksList.item || {}).checks === "fail" ? checksList.qv.cDanger : checksList.qv.cSub
        font.family: checksList.qv.mono
        font.pixelSize: checksList.qv.px(12)
    }
}
