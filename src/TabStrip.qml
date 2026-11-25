import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// A thin, quiet tab strip: equal-width tabs, the current one marked with the
// accent, a close button on hover, middle-click to close, and + at the end.
Rectangle {
    id: strip

    property var titles: []
    property var states: []
    property int currentIndex: 0

    signal activated(int index)
    signal closeRequested(int index)
    signal newTabRequested()
    signal menuRequested(int index, real x, real y)
    signal moveRequested(int from, int to)

    // The slot the dragged tab is in now. The delegate that started the drag
    // keeps its own index while the tab moves away from it, so the drag
    // tracks the slot here instead.
    property int dragSlot: -1

    implicitHeight: 32
    color: appTheme.surface

    // Tabs share the full width, so with two tabs the boundary sits right
    // above a pane split at the middle; the + floats over the right end.
    Row {
        id: tabs
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: parent.bottom

        Repeater {
            model: strip.titles.length
            delegate: Item {
                id: tab
                required property int index
                readonly property bool selected: index === strip.currentIndex
                width: tabs.width / Math.max(1, strip.titles.length)
                height: tabs.height

                Rectangle {
                    anchors.fill: parent
                    color: tab.selected ? appTheme.background : hover.hovered ? Qt.lighter(appTheme.surface, 1.15) : "transparent"
                }
                Rectangle {
                    visible: tab.selected
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: 2
                    color: appTheme.accent
                }
                Rectangle {
                    visible: tab.index > 0 && !tab.selected && tab.index - 1 !== strip.currentIndex
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    width: 1
                    height: parent.height * 0.45
                    color: appTheme.muted
                }
                // The tab's agent state: pulsing while working, solid when it
                // needs you or finished.
                Rectangle {
                    readonly property string agentState: strip.states[tab.index] || "idle"
                    visible: agentState !== "idle"
                    anchors.left: parent.left
                    anchors.leftMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    width: 7
                    height: 7
                    radius: 3.5
                    color: agentState === "ready" ? appTheme.palette(3) : agentState === "done" ? appTheme.palette(2) : appTheme.accent
                    SequentialAnimation on opacity {
                        running: parent.agentState === "working"
                        loops: Animation.Infinite
                        alwaysRunToEnd: true
                        NumberAnimation { from: 1; to: 0.35; duration: 700; easing.type: Easing.InOutSine }
                        NumberAnimation { from: 0.35; to: 1; duration: 700; easing.type: Easing.InOutSine }
                    }
                }
                Text {
                    anchors.fill: parent
                    anchors.leftMargin: 28
                    anchors.rightMargin: 28
                    text: strip.titles[tab.index] || qsTr("Shell")
                    color: appTheme.foreground
                    opacity: tab.selected ? 1.0 : 0.6
                    font.pixelSize: 12
                    elide: Text.ElideMiddle
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
                HoverHandler { id: hover }
                // Drag a tab along the strip to reorder; it swaps places as
                // the pointer crosses into a neighbour's slot.
                DragHandler {
                    target: null
                    xAxis.enabled: true
                    yAxis.enabled: false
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
                        const x = tab.mapToItem(tabs, centroid.position.x, 0).x
                        const slot = Math.max(0, Math.min(strip.titles.length - 1, Math.floor(x / tab.width)))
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
                    visible: hover.hovered
                    anchors.right: parent.right
                    // The last tab's close button sits left of the +.
                    anchors.rightMargin: tab.index === strip.titles.length - 1 ? plus.width + 4 : 10
                    anchors.verticalCenter: parent.verticalCenter
                    text: "×"
                    color: closeHover.hovered ? appTheme.accent : appTheme.foreground
                    font.pixelSize: 15
                    HoverHandler { id: closeHover }
                    TapHandler { onTapped: strip.closeRequested(tab.index) }
                }
            }
        }
    }

    Text {
        id: plus
        z: 1
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: 36
        text: "+"
        color: plusHover.hovered ? appTheme.accent : appTheme.foreground
        opacity: plusHover.hovered ? 1 : 0.6
        font.pixelSize: 17
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        HoverHandler { id: plusHover }
        TapHandler { onTapped: strip.newTabRequested() }
    }
}
