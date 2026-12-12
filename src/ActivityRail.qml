import QtQuick
import QtQuick.Controls
import QtQuick.Shapes

// The 48px icon rail on the window's left edge, as in the Mac app: one icon
// per sidebar panel, the selected one in the text color and the rest muted.
// Clicking a new icon shows its panel; clicking the selected one toggles the
// sidebar. The Agents icon carries a red badge counting agents that need you
// (asking for input, or failed) plus edits waiting for review; the Queue
// icon one counting queue items that need you plus agents' proposed plans.
Rectangle {
    id: rail
    property string panel: "agents"
    property bool sidebarVisible: false
    property int badge: 0
    property int queueBadge: 0
    signal panelClicked(string id)

    // `[window] ui_scale` makes these, and everything else, bigger.
    readonly property int iconSize: 26
    readonly property int buttonSize: iconSize + 18
    width: buttonSize + 8
    color: appTheme.mantle

    // The icons, drawn as vectors by the scene graph so they stay sharp at
    // any interface size and fractional scale (rendered SVG bitmaps blurred).
    // `d` is SVG path data on a `box`-unit square; `fill` icons are solid
    // shapes, the rest stroked outlines.
    // Changes is VS Code's Codicons "source-control" (microsoft/vscode-codicons,
    // CC BY 4.0), as the Mac app uses for Git.
    readonly property var panels: [
        {
            id: "files", tip: qsTr("Files (Ctrl+Shift+E)"), box: 24,
            d: "M3 7a2 2 0 0 1 2-2h4l2 2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z"
        },
        {
            id: "agents", tip: qsTr("Agents (Ctrl+Shift+A)"), box: 24,
            d: "M10 3.5c.7 4.6 2.4 6.3 7 7-4.6.7-6.3 2.4-7 7-.7-4.6-2.4-6.3-7-7 4.6-.7 6.3-2.4 7-7z"
               + "M18.5 14.5c.3 1.9 1 2.6 2.9 2.9-1.9.3-2.6 1-2.9 2.9-.3-1.9-1-2.6-2.9-2.9 1.9-.3 2.6-1 2.9-2.9z"
               + "M18 2.5c.2 1.3.7 1.8 2 2-1.3.2-1.8.7-2 2-.2-1.3-.7-1.8-2-2 1.3-.2 1.8-.7 2-2z"
        },
        {
            id: "search", tip: qsTr("Search (Ctrl+Shift+Alt+F)"), box: 24,
            d: "M17.5 11a6.5 6.5 0 1 1-13 0a6.5 6.5 0 1 1 13 0zM20 20l-4.2-4.2"
        },
        {
            id: "changes", tip: qsTr("Changes (Ctrl+Shift+G)"), box: 24, fill: true, inset: 1.5,
            d: "M21 8.25C21 6.1815 19.3185 4.5 17.25 4.5C15.1815 4.5 13.5 6.1815 13.5 8.25C13.5 10.023 14.739 11.5035 16.395 11.892C16.116 12.819 15.2655 13.5 14.25 13.5H9.75C8.9025 13.5 8.1285 13.7925 7.5 14.268V7.4235C9.21 7.0755 10.5 5.5605 10.5 3.75C10.5 1.6815 8.8185 0 6.75 0C4.6815 0 3 1.6815 3 3.75C3 5.562 4.29 7.0755 6 7.4235V16.575C4.29 16.923 3 18.438 3 20.2485C3 22.317 4.6815 23.9985 6.75 23.9985C8.8185 23.9985 10.5 22.317 10.5 20.2485C10.5 18.4755 9.261 16.995 7.605 16.6065C7.884 15.6795 8.7345 14.9985 9.75 14.9985H14.25C16.0845 14.9985 17.61 13.6725 17.931 11.9295C19.674 11.607 21 10.0845 21 8.25ZM4.5 3.75C4.5 2.5095 5.5095 1.5 6.75 1.5C7.9905 1.5 9 2.5095 9 3.75C9 4.9905 7.9905 6 6.75 6C5.5095 6 4.5 4.9905 4.5 3.75ZM9 20.25C9 21.4905 7.9905 22.5 6.75 22.5C5.5095 22.5 4.5 21.4905 4.5 20.25C4.5 19.0095 5.5095 18 6.75 18C7.9905 18 9 19.0095 9 20.25ZM17.25 10.5C16.0095 10.5 15 9.4905 15 8.25C15 7.0095 16.0095 6 17.25 6C18.4905 6 19.5 7.0095 19.5 8.25C19.5 9.4905 18.4905 10.5 17.25 10.5Z"
        }
    ]

    // The queue's icon (experimental): a checklist, the first item done.
    readonly property var queuePanel: ({
        id: "queue", tip: qsTr("Queue (Ctrl+Shift+Q)"), box: 24,
        d: "M3.5 6l1.5 1.5 3-3M11 6h9.5"
           + "M7 12a1.5 1.5 0 1 1-3 0a1.5 1.5 0 1 1 3 0zM11 12h9.5"
           + "M7 18a1.5 1.5 0 1 1-3 0a1.5 1.5 0 1 1 3 0zM11 18h9.5"
    })
    readonly property var shownPanels: config.queueEnabled ? panels.concat([queuePanel]) : panels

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
            model: rail.shownPanels
            delegate: Item {
                id: button
                required property var modelData
                readonly property bool selected: rail.panel === modelData.id
                width: rail.buttonSize
                height: rail.buttonSize

                Shape {
                    id: glyph
                    readonly property real inset: button.modelData.inset || 0
                    readonly property real box: button.modelData.box
                    readonly property color tint: button.selected ? appTheme.foreground : appTheme.overlay0
                    x: Math.round((parent.width - width) / 2)
                    y: Math.round((parent.height - height) / 2)
                    width: rail.iconSize
                    height: rail.iconSize
                    preferredRendererType: Shape.CurveRenderer
                    opacity: press.pressed ? 0.7 : 1
                    ShapePath {
                        // The box, less any inset, scaled to the icon.
                        scale: Qt.size((glyph.width - 2 * glyph.inset) / glyph.box, (glyph.height - 2 * glyph.inset) / glyph.box)
                        fillColor: button.modelData.fill ? glyph.tint : "transparent"
                        strokeColor: button.modelData.fill ? "transparent" : glyph.tint
                        strokeWidth: button.modelData.fill ? 0 : 1.75
                        capStyle: ShapePath.RoundCap
                        joinStyle: ShapePath.RoundJoin
                        startX: 0
                        startY: 0
                        PathSvg { path: button.modelData.d }
                    }
                    transform: Translate { x: glyph.inset; y: glyph.inset }
                }

                // Agents: tabs waiting for input plus edits waiting for
                // review. Queue: items in review, blocked or stale, plus
                // proposed plans.
                Rectangle {
                    readonly property int count: button.modelData.id === "agents" ? rail.badge
                                               : button.modelData.id === "queue" ? rail.queueBadge : 0
                    objectName: "railBadge_" + button.modelData.id
                    visible: count > 0
                    x: parent.width - 12
                    y: -2
                    width: 14
                    height: 14
                    radius: 7
                    color: appTheme.error
                    Text {
                        anchors.centerIn: parent
                        text: parent.count > 9 ? "9+" : String(parent.count)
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
