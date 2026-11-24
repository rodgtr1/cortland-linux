import QtQuick
import QtQuick.Window
import Cortland.Proto

Window {
    id: win
    width: 960
    height: 600
    visible: true
    color: "#1a1b26"
    title: term.title.length > 0 ? term.title : "Cortland (prototype)"

    TerminalItem {
        id: term
        objectName: "terminal"
        anchors.fill: parent
        focus: true
        fontFamily: "JetBrainsMono Nerd Font"
        fontSize: 11
        command: proto.command
        onFinished: (code) => { if (!proto.scripted) Qt.quit() }
    }
}
