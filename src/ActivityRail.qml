import QtQuick
import QtQuick.Controls

// The 48px icon rail on the window's left edge, as in the Mac app: one icon
// per sidebar panel, the selected one in the text color and the rest muted.
// Clicking a new icon shows its panel; clicking the selected one toggles the
// sidebar. The Agents icon carries a red badge counting tabs that need input
// plus edits waiting for review.
Rectangle {
    id: rail
    property string panel: "agents"
    property bool sidebarVisible: false
    property int badge: 0
    signal panelClicked(string id)

    // `[window] ui_scale` makes these, and everything else, bigger.
    readonly property int iconSize: 26
    readonly property int buttonSize: iconSize + 18
    width: buttonSize + 8
    color: appTheme.mantle

    // Stroked 24x24 outlines, tinted by rewriting the stroke color.
    readonly property var panels: [
        {
            id: "files", tip: qsTr("Files (Ctrl+Shift+E)"),
            svg: '<path d="M3 7a2 2 0 0 1 2-2h4l2 2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z"/>'
        },
        {
            id: "agents", tip: qsTr("Agents (Ctrl+Shift+A)"),
            svg: '<path d="M10 3.5c.7 4.6 2.4 6.3 7 7-4.6.7-6.3 2.4-7 7-.7-4.6-2.4-6.3-7-7 4.6-.7 6.3-2.4 7-7z"/>'
                 + '<path d="M18.5 14.5c.3 1.9 1 2.6 2.9 2.9-1.9.3-2.6 1-2.9 2.9-.3-1.9-1-2.6-2.9-2.9 1.9-.3 2.6-1 2.9-2.9z"/>'
                 + '<path d="M18 2.5c.2 1.3.7 1.8 2 2-1.3.2-1.8.7-2 2-.2-1.3-.7-1.8-2-2 1.3-.2 1.8-.7 2-2z"/>'
        },
        {
            id: "search", tip: qsTr("Search (Ctrl+Shift+Alt+F)"),
            svg: '<circle cx="11" cy="11" r="6.5"/><path d="M20 20l-4.2-4.2"/>'
        },
        {
            id: "git", tip: qsTr("Git (Ctrl+Shift+G)"),
            svg: '<circle cx="6" cy="6" r="2.2"/><circle cx="6" cy="18" r="2.2"/><circle cx="18" cy="9" r="2.2"/>'
                 + '<path d="M6 8.2v7.6M18 11.2c0 3.5-3 4.3-9.8 5.6"/>'
        },
        {
            id: "worktrees", tip: qsTr("Worktrees"),
            svg: '<circle cx="6" cy="5" r="2.2"/><circle cx="18" cy="5" r="2.2"/><circle cx="12" cy="19" r="2.2"/>'
                 + '<path d="M6 7.2V9a3 3 0 0 0 3 3h6a3 3 0 0 0 3-3V7.2M12 12v4.8"/>'
        },
        {
            id: "hosts", tip: qsTr("Hosts (Ctrl+Shift+H)"),
            svg: '<rect x="3" y="4" width="18" height="7" rx="1.5"/><rect x="3" y="13" width="18" height="7" rx="1.5"/>'
                 + '<path d="M7 7.5h.01M7 16.5h.01"/>'
        }
    ]

    function icon(body, color) {
        return "data:image/svg+xml;utf8," + encodeURIComponent(
            '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="' + color
            + '" stroke-width="1.75" stroke-linecap="round" stroke-linejoin="round">' + body + '</svg>')
    }

    // The hairline between the rail and the sidebar.
    Rectangle {
        anchors.right: parent.right
        width: 1
        height: parent.height
        color: appTheme.surface0
    }

    Column {
        x: 4
        y: config.padding + 4
        spacing: 4
        Repeater {
            model: rail.panels
            delegate: Item {
                id: button
                required property var modelData
                readonly property bool selected: rail.panel === modelData.id
                width: rail.buttonSize
                height: rail.buttonSize

                Image {
                    anchors.centerIn: parent
                    width: rail.iconSize
                    height: rail.iconSize
                    sourceSize: Qt.size(rail.iconSize * 2, rail.iconSize * 2)
                    source: rail.icon(button.modelData.svg, button.selected ? appTheme.foreground : appTheme.overlay0)
                    opacity: press.pressed ? 0.7 : 1
                }

                // Tabs waiting for input plus edits waiting for review.
                Rectangle {
                    visible: button.modelData.id === "agents" && rail.badge > 0
                    x: parent.width - 12
                    y: -2
                    width: 14
                    height: 14
                    radius: 7
                    color: appTheme.error
                    Text {
                        anchors.centerIn: parent
                        text: rail.badge > 9 ? "9+" : String(rail.badge)
                        color: "white"
                        font.pixelSize: 9
                        font.bold: true
                    }
                }

                HoverHandler { id: hover }
                TapHandler { id: press; onTapped: rail.panelClicked(button.modelData.id) }
                ToolTip.visible: hover.hovered
                ToolTip.delay: 600
                ToolTip.text: modelData.tip
            }
        }
    }
}
