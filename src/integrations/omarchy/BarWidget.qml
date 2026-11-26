import QtQuick
import QtQuick.Shapes
import Quickshell
import Quickshell.Io
import qs.Commons
import qs.Ui

// Cortland's agents in the Omarchy bar, installed from Cortland's
// Preferences → Integrations. It follows `cortland-ctl status --follow`,
// which prints a line of JSON whenever the counts change, and hides while
// Cortland isn't running. Click: raise Cortland on the next agent needing
// you (cortland-ctl attention).
BarWidget {
  id: root
  moduleName: "cortland.agents"

  // Filled in by Cortland when it installs the widget.
  readonly property string ctl: "@CORTLAND_CTL@"

  property var status: ({ alt: "off", attention: 0, working: 0, tooltip: "" })
  readonly property bool running: status.alt !== "off"
  readonly property bool busy: status.attention > 0 || status.working > 0
  // Only there when there's something to see, unless the person asks.
  readonly property bool hideWhenIdle: setting("hideWhenIdle", true) !== false
  readonly property color iconColor: status.attention > 0 && bar ? bar.urgent
                                   : bar ? bar.barForeground : "white"

  visible: running && (busy || !hideWhenIdle)
  implicitWidth: visible ? button.implicitWidth : 0
  implicitHeight: button.implicitHeight

  Process {
    id: follow
    command: [root.ctl, "status", "--follow"]
    running: true
    stdout: SplitParser {
      onRead: function(line) {
        try { root.status = JSON.parse(line) } catch (e) {}
      }
    }
    // It runs until the bar goes; if it ever stops, start it again.
    onExited: restart.start()
  }
  Timer {
    id: restart
    interval: 3000
    onTriggered: follow.running = true
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    // Cortland's logo in one color: a rounded tile with its >_ cut out, so
    // the bar shows through, drawn like Omarchy's own shape icons.
    iconComponent: Component {
      Item {
        id: logo
        // The logo is drawn on a 64-unit square.
        readonly property real u: width / 64
        width: button.iconSize
        height: button.iconSize
        implicitWidth: button.iconSize
        implicitHeight: button.iconSize
        Shape {
          anchors.fill: parent
          antialiasing: true
          layer.enabled: true
          layer.samples: 4
          ShapePath {
            fillColor: root.iconColor
            fillRule: ShapePath.OddEvenFill
            strokeWidth: -1
            PathRectangle { x: 0; y: 0; width: 64 * logo.u; height: 64 * logo.u; radius: 14 * logo.u }
            PathMove { x: 13 * logo.u; y: 23.5 * logo.u }
            PathLine { x: 17.5 * logo.u; y: 19 * logo.u }
            PathLine { x: 31.5 * logo.u; y: 32 * logo.u }
            PathLine { x: 17.5 * logo.u; y: 45 * logo.u }
            PathLine { x: 13 * logo.u; y: 40.5 * logo.u }
            PathLine { x: 22.5 * logo.u; y: 32 * logo.u }
            PathLine { x: 13 * logo.u; y: 23.5 * logo.u }
            PathRectangle { x: 34 * logo.u; y: 38 * logo.u; width: 17 * logo.u; height: 7 * logo.u; radius: 3 * logo.u }
          }
        }
      }
    }
    labelText: root.status.attention > 0 ? String(root.status.attention)
             : root.status.working > 0 ? String(root.status.working) : ""
    active: root.status.attention > 0
    // The icon's slot, plus just enough for the count beside it.
    slotSize: Style.bar.iconSlot + (labelText !== "" && !root.vertical ? countWidth.width + Style.space(4) : 0)
    foreground: root.iconColor
    tooltipText: root.status.tooltip || "Cortland"
    TextMetrics {
      id: countWidth
      font.family: button.fontFamily
      font.pixelSize: button.fontSize
      text: button.labelText
    }
    onPressed: function(b) {
      if (b === Qt.LeftButton) Quickshell.execDetached([root.ctl, "attention"])
    }
  }
}
