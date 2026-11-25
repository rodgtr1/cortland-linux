import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Preferences. For now the Agents page: hook each agent CLI into Cortland so
// its state, context usage, and cost show up live. Everything else lives in
// config.toml, which applies live too.
Dialog {
    id: dialog
    title: qsTr("Preferences")
    modal: true
    standardButtons: Dialog.Close
    // Corners match the windows (Hyprland's rounding), as in every Omarchy app.
    Material.roundedScale: appTheme.radius
    // A fixed width: Material's Dialog derives its natural width from its
    // button bar, which takes its width from the dialog, a binding loop.
    implicitWidth: Math.min(560, parent ? parent.width - 80 : 560)

    ColumnLayout {
        width: dialog.availableWidth
        spacing: 14

        Label {
            Layout.fillWidth: true
            text: qsTr("Agents")
            font.pixelSize: 15
            font.weight: Font.DemiBold
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            opacity: 0.75
            text: qsTr("Installing adds Cortland's hooks to the agent's own settings, so its state, context usage, and cost show up live, and Claude Code's file edits can go through Cortland. The hooks stay silent when Cortland isn't running. Safe to run more than once.")
        }

        Repeater {
            model: agentInstaller.agents
            delegate: RowLayout {
                required property var modelData
                Layout.fillWidth: true
                spacing: 12
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2
                    Label { text: modelData.name; font.weight: Font.Medium }
                    Label {
                        opacity: 0.7
                        font.pixelSize: 12
                        text: modelData.installed ? qsTr("Integration installed.")
                            : modelData.detected ? qsTr("Detected. Integration not installed.")
                            : qsTr("Not detected on this machine.")
                    }
                }
                Button {
                    text: modelData.installed ? qsTr("Reinstall") : qsTr("Install")
                    enabled: modelData.detected
                    onClicked: agentInstaller.install(modelData.id)
                }
            }
        }

        Label {
            visible: agentInstaller.lastError.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: appTheme.palette(1)
            text: agentInstaller.lastError
        }

        Label {
            Layout.fillWidth: true
            Layout.topMargin: 8
            wrapMode: Text.WordWrap
            opacity: 0.6
            font.pixelSize: 12
            text: qsTr("Other settings are in %1 and apply as soon as the file is saved.").arg(config.path)
        }
    }
}
