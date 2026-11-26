import QtQuick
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
  readonly property bool hideWhenIdle: setting("hideWhenIdle", false) === true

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
    // nf-md-console: Cortland is a terminal (Omarchy's Agents widget has the robot)
    text: "\udb80\udd8d"
    labelText: root.status.attention > 0 ? String(root.status.attention)
             : root.status.working > 0 ? String(root.status.working) : ""
    active: root.status.attention > 0
    slotSize: Style.bar.statusSlot
    tooltipText: root.status.tooltip || "Cortland"
    onPressed: function(b) {
      if (b === Qt.LeftButton) Quickshell.execDetached([root.ctl, "attention"])
    }
  }
}
