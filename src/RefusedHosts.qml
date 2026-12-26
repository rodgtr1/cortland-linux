import QtQuick

// The hosts a pane's sandbox refused (Sandbox::describeRefused): each with its
// port and how often, and the line in config.toml that would allow it, to copy.
// Copying is all it does: only the person changes that file.
Column {
    id: refused
    objectName: "refusedHosts"
    property var hosts: []
    property int dropped: 0
    property color textColor: appTheme.foreground
    property color subColor: appTheme.subtext0
    property color boxColor: appTheme.background
    property int pixelSize: 12
    readonly property string mono: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
    readonly property bool canAllow: hosts.some(h => !!h.config_line)
    spacing: Math.round(pixelSize * 0.8)

    Repeater {
        model: refused.hosts
        delegate: Column {
            id: row
            required property var modelData
            width: refused.width
            spacing: 4
            Text {
                objectName: "refusedHost"
                width: parent.width
                // The program in the sandbox chose the name.
                textFormat: Text.PlainText
                wrapMode: Text.WrapAnywhere
                text: {
                    const h = row.modelData
                    const at = h.host.indexOf(":") >= 0 ? "[" + h.host + "]:" + h.port : h.host + ":" + h.port
                    return h.count === 1 ? qsTr("%1 · refused once").arg(at) : qsTr("%1 · refused %2 times").arg(at).arg(h.count)
                }
                color: refused.textColor
                font.pixelSize: refused.pixelSize
                font.weight: Font.Medium
            }
            Text {
                objectName: "refusedNote"
                width: parent.width
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                text: row.modelData.config_line ? qsTr("To allow it, under %1:").arg(row.modelData.config_table)
                                                : (row.modelData.note || "")
                color: refused.subColor
                font.pixelSize: refused.pixelSize - 1
            }
            Rectangle {
                visible: !!row.modelData.config_line
                width: parent.width
                height: visible ? line.implicitHeight + 12 : 0
                radius: 6
                color: refused.boxColor
                TextEdit {
                    id: line
                    objectName: "refusedConfigLine"
                    x: 8; y: 6
                    width: copy.x - 16
                    readOnly: true
                    selectByMouse: true
                    textFormat: TextEdit.PlainText
                    wrapMode: TextEdit.Wrap
                    text: row.modelData.config_line || ""
                    color: refused.textColor
                    font.family: refused.mono
                    font.pixelSize: refused.pixelSize - 1
                }
                Text {
                    id: copy
                    objectName: "refusedCopy"
                    property bool copied: false
                    signal clicked()
                    onClicked: { desktop.copyText(line.text); copied = true }
                    anchors.right: parent.right
                    anchors.rightMargin: 8
                    y: 6
                    text: copied ? qsTr("Copied") : qsTr("Copy")
                    color: appTheme.accent
                    font.pixelSize: refused.pixelSize - 1
                    MouseArea {
                        anchors.fill: parent
                        anchors.margins: -5
                        cursorShape: Qt.PointingHandCursor
                        onClicked: copy.clicked()
                    }
                }
            }
        }
    }
    Text {
        visible: refused.dropped > 0
        width: parent.width
        wrapMode: Text.WordWrap
        text: qsTr("Refusals of other hosts, before these: %1").arg(refused.dropped)
        color: refused.subColor
        font.pixelSize: refused.pixelSize - 1
    }
    Text {
        visible: refused.canAllow
        width: parent.width
        wrapMode: Text.WordWrap
        text: qsTr("Each line takes the place of the allow_hosts line there now, in ~/.config/cortland/config.toml. It counts for panes started after that, not this one. A host you allow can receive anything the agent can read.")
        color: refused.subColor
        font.pixelSize: refused.pixelSize - 1
    }
}
