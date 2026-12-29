import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// The tab strip, as in the Mac app: a 36px band with equal-width tabs
// (120-200px) from the left, 1px apart. The active tab is lighter with an
// accent bar along its bottom; every tab shows its close button. A dot shows
// the tab's agent state (yellow blinking while working, green when it needs
// you, blue when done), ✗ a failed last command, ● unsaved edits, and a branch
// glyph a linked worktree. The tooltip says what the active pane's agent is
// doing and for what, and how the pane's last command went. Drag to reorder;
// right-click for Rename, Continue in Fresh Session, and Close.
Rectangle {
    id: strip

    // One entry per tab: { title, state, failed, lastCommand, unsaved,
    // worktree, shortId, work }. work: what the active pane's agent is doing
    // and for what (Automation::agentLines).
    property var tabsInfo: []
    property int currentIndex: 0

    signal activated(int index)
    signal closeRequested(int index)
    signal menuRequested(int index, real x, real y)
    signal stripMenuRequested(real x, real y)
    signal moveRequested(int from, int to)

    // The slot the dragged tab is in now. The delegate that started the drag
    // keeps its own index while the tab moves away from it, so the drag
    // tracks the slot here instead.
    property int dragSlot: -1
    readonly property real tabWidth: Math.max(120, Math.min(200, (width - (tabsInfo.length - 1)) / Math.max(1, tabsInfo.length)))

    implicitHeight: 36
    color: appTheme.mantle

    // The working dot steps between yellow and a darker yellow every half
    // second, as the Mac one does.
    property bool pulse: false
    Timer {
        interval: 500
        repeat: true
        running: strip.tabsInfo.some(t => t.state === "working")
        onTriggered: strip.pulse = !strip.pulse
        onRunningChanged: if (!running) strip.pulse = false
    }

    TapHandler {
        acceptedButtons: Qt.RightButton
        onTapped: (point) => strip.stripMenuRequested(point.position.x, point.position.y)
    }

    Row {
        id: row
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        spacing: 1

        Repeater {
            model: strip.tabsInfo.length
            delegate: Item {
                id: tab
                required property int index
                readonly property var info: strip.tabsInfo[index] || ({})
                readonly property bool selected: index === strip.currentIndex
                width: strip.tabWidth
                height: 32

                Rectangle {
                    anchors.fill: parent
                    topLeftRadius: 5
                    topRightRadius: 5
                    color: tab.selected ? appTheme.surface0 : appTheme.crust
                }
                Rectangle {
                    visible: tab.selected
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: 2
                    radius: 1
                    color: appTheme.accent
                }

                Row {
                    id: label
                    anchors.verticalCenter: parent.verticalCenter
                    // Centered in the space left of the close button.
                    x: 12 + Math.max(0, (tab.width - 12 - 34 - implicitWidth) / 2)
                    spacing: 5
                    readonly property real prefixWidth: (tab.info.state === "working" || tab.info.state === "ready" || tab.info.state === "done" ? 12 : 0)
                                                        + (tab.info.failed === true ? 13 : 0)
                                                        + (tab.info.unsaved === true ? unsavedMark.implicitWidth + spacing : 0)
                                                        + (tab.info.worktree === true ? 14 : 0)

                    Rectangle {
                        visible: tab.info.state === "working" || tab.info.state === "ready" || tab.info.state === "done"
                        anchors.verticalCenter: parent.verticalCenter
                        width: 7
                        height: 7
                        radius: 3.5
                        color: tab.info.state === "ready" ? appTheme.success
                             : tab.info.state === "done" ? appTheme.accent
                             : strip.pulse ? Qt.darker(appTheme.warning, 1.43) : appTheme.warning
                    }
                    Text {
                        visible: tab.info.failed === true
                        anchors.verticalCenter: parent.verticalCenter
                        text: "✗"
                        color: appTheme.error
                        font.pixelSize: 10
                        font.bold: true
                    }
                    Text {
                        id: unsavedMark
                        objectName: "unsavedMark"
                        visible: tab.info.unsaved === true
                        anchors.verticalCenter: parent.verticalCenter
                        text: "●"
                        color: title.color
                        font.pixelSize: 9
                    }
                    VectorIcon {
                        visible: tab.info.worktree === true
                        anchors.verticalCenter: parent.verticalCenter
                        width: 9
                        height: 9
                        svg: '<circle cx="6" cy="5" r="2.2"/><circle cx="18" cy="5" r="2.2"/><circle cx="12" cy="19" r="2.2"/>'
                             + '<path d="M6 7.2V9a3 3 0 0 0 3 3h6a3 3 0 0 0 3-3V7.2M12 12v4.8"/>'
                        color: appTheme.overlay0
                        strokeWidth: 2.4
                    }
                    Text {
                        id: title
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.min(implicitWidth, tab.width - 12 - 34 - label.prefixWidth
                                        - (shortIdLabel.visible ? shortIdLabel.implicitWidth + label.spacing : 0))
                        text: tab.info.title || qsTr("Terminal")
                        color: tab.selected ? appTheme.foreground : appTheme.overlay0
                        font.pixelSize: 12
                        elide: Text.ElideMiddle
                    }
                    // The pane's short id, for "look at #482".
                    Text {
                        id: shortIdLabel
                        visible: (tab.info.shortId || "").length > 0
                        anchors.verticalCenter: parent.verticalCenter
                        text: "#" + (tab.info.shortId || "")
                        color: appTheme.overlay0
                        opacity: tab.selected ? 1 : 0.8
                        font.pixelSize: 11
                    }
                }

                readonly property string lastCommand: info.lastCommand || ""
                readonly property string work: info.work || ""
                ToolTip.visible: tabHover.hovered && (title.truncated || lastCommand.length > 0 || work.length > 0)
                ToolTip.delay: 800
                ToolTip.text: [title.text, work, lastCommand].filter(t => t.length > 0).join("\n")
                HoverHandler { id: tabHover }

                // Drag a tab along the strip to reorder; it swaps places as
                // the pointer crosses into a neighbour's slot.
                DragHandler {
                    target: null
                    xAxis.enabled: true
                    yAxis.enabled: false
                    dragThreshold: 6
                    onActiveChanged: {
                        if (active) {
                            strip.dragSlot = tab.index
                            strip.activated(tab.index)
                        } else {
                            strip.dragSlot = -1
                        }
                    }
                    onCentroidChanged: {
                        if (!active || strip.dragSlot < 0) return
                        const x = tab.mapToItem(row, centroid.position.x, 0).x
                        const slot = Math.max(0, Math.min(strip.tabsInfo.length - 1, Math.round((x - strip.tabWidth / 2) / (strip.tabWidth + 1))))
                        if (slot !== strip.dragSlot) {
                            strip.moveRequested(strip.dragSlot, slot)
                            strip.dragSlot = slot
                        }
                    }
                }
                TapHandler {
                    acceptedButtons: Qt.LeftButton
                    onTapped: strip.activated(tab.index)
                }
                TapHandler {
                    acceptedButtons: Qt.MiddleButton
                    onTapped: strip.closeRequested(tab.index)
                }
                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: (point) => {
                        const p = tab.mapToItem(strip, point.position.x, point.position.y)
                        strip.menuRequested(tab.index, p.x, p.y)
                    }
                }

                Text {
                    anchors.right: parent.right
                    anchors.rightMargin: 8
                    anchors.verticalCenter: parent.verticalCenter
                    width: 16
                    height: 16
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    text: "×"
                    color: closeHover.hovered ? appTheme.foreground : appTheme.overlay0
                    font.pixelSize: 12
                    font.weight: Font.Medium
                    HoverHandler { id: closeHover }
                    TapHandler { onTapped: strip.closeRequested(tab.index) }
                }
            }
        }
    }
}
