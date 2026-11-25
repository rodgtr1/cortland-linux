import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// The Hosts panel, as on the Mac: the hosts in ~/.ssh/config (and the files
// it includes). Double-click, or Enter, opens a new tab running `ssh <host>`.
Item {
    id: panel
    property bool shown: false
    signal connect(string command, string title)

    property var hosts: []
    function refresh() { hosts = sshHosts.list() }
    onShownChanged: if (shown) refresh()
    Component.onCompleted: refresh()

    function svg(body, color) {
        return "data:image/svg+xml;utf8," + encodeURIComponent(
            '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="' + color
            + '" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">' + body + '</svg>')
    }
    readonly property real ts: config.sidebarTextScale

    Item {
        id: bar
        width: parent.width
        height: Math.round(30 * panel.ts)
        Text {
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("SSH CONFIG")
            color: appTheme.overlay0
            font.pixelSize: Math.round(10 * panel.ts)
            font.weight: Font.DemiBold
        }
        Item {
            anchors.right: parent.right
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            width: 24
            height: 24
            Image {
                anchors.centerIn: parent
                width: 16
                height: 16
                sourceSize: Qt.size(32, 32)
                source: panel.svg('<path d="M20 11a8 8 0 1 0-2.3 5.7"/><path d="M20 4v7h-7"/>',
                                  refreshHover.hovered ? appTheme.foreground : appTheme.overlay0)
            }
            HoverHandler { id: refreshHover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: panel.refresh() }
            ToolTip.visible: refreshHover.hovered
            ToolTip.delay: 600
            ToolTip.text: qsTr("Refresh hosts")
        }
    }

    ListView {
        id: list
        anchors.top: bar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        clip: true
        model: panel.hosts
        currentIndex: -1
        boundsBehavior: Flickable.StopAtBounds
        activeFocusOnTab: true
        ScrollBar.vertical: ScrollBar {}

        delegate: Rectangle {
            id: row
            required property var modelData
            required property int index
            width: ListView.view.width
            height: Math.round((modelData.detail.length > 0 ? 40 : 26) * panel.ts)
            color: ListView.isCurrentItem ? appTheme.surface0 : hover.hovered ? Qt.lighter(appTheme.mantle, 1.25) : "transparent"
            HoverHandler { id: hover }
            TapHandler {
                onTapped: { list.currentIndex = row.index; list.forceActiveFocus() }
                onDoubleTapped: panel.connect(row.modelData.command, row.modelData.alias)
            }
            ToolTip.visible: hover.hovered
            ToolTip.delay: 800
            ToolTip.text: qsTr("Double-click to connect to %1").arg(row.modelData.alias)

            Image {
                id: icon
                x: 12
                anchors.verticalCenter: parent.verticalCenter
                width: Math.round(14 * panel.ts)
                height: width
                sourceSize: Qt.size(28, 28)
                source: panel.svg('<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M7 9l3 3-3 3M13 15h4"/>', appTheme.accent)
            }
            Column {
                anchors.left: icon.right
                anchors.leftMargin: 8
                anchors.right: parent.right
                anchors.rightMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                Text {
                    width: parent.width
                    text: row.modelData.alias
                    color: appTheme.foreground
                    font.pixelSize: Math.round(13 * panel.ts)
                    elide: Text.ElideRight
                }
                Text {
                    visible: row.modelData.detail.length > 0
                    width: parent.width
                    text: row.modelData.detail
                    color: appTheme.overlay0
                    font.pixelSize: Math.round(11 * panel.ts)
                    elide: Text.ElideMiddle
                }
            }
        }

        Keys.onReturnPressed: if (currentIndex >= 0) panel.connect(panel.hosts[currentIndex].command, panel.hosts[currentIndex].alias)
        Keys.onUpPressed: currentIndex = Math.max(0, currentIndex - 1)
        Keys.onDownPressed: currentIndex = Math.min(count - 1, currentIndex + 1)

        Text {
            x: 12
            visible: list.count === 0
            text: qsTr("No hosts in ~/.ssh/config")
            color: appTheme.overlay0
            font.pixelSize: Math.round(12 * panel.ts)
        }
    }
}
