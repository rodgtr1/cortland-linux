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
            Layout.topMargin: 10
            text: qsTr("Approvals")
            font.pixelSize: 15
            font.weight: Font.DemiBold
        }
        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            opacity: 0.75
            text: qsTr("How much agents may do without asking. Applies to the next agent started in a pane.")
        }
        ButtonGroup { id: modeGroup }
        Repeater {
            model: [
                { mode: "ask", title: qsTr("Ask before changes"),
                  detail: qsTr("Claude Code edits come to Cortland for review; Codex runs read-only and asks before going further.") },
                { mode: "auto", title: qsTr("Auto-approve edits inside the workspace"),
                  detail: qsTr("Edits inside the project directory apply without asking. Anything outside it still asks.") },
                { mode: "review", title: qsTr("Auto inside the workspace, safety-reviewed"),
                  detail: qsTr("The same, with requests that cross the workspace boundary going to the agent's own reviewer instead of you.") },
                { mode: "bypass", title: qsTr("Full access (no prompts, no sandbox)"),
                  detail: qsTr("No boundary and no prompts anywhere.") }
            ]
            delegate: RadioButton {
                required property var modelData
                Layout.fillWidth: true
                ButtonGroup.group: modeGroup
                checked: config.approvalMode === modelData.mode
                onClicked: config.setString("approval", "mode", modelData.mode)
                // With text set, Material puts the circle at the left instead
                // of centering it over the labels; it then lines up with the title.
                text: modelData.title
                Binding { target: indicator; property: "y"; value: topPadding + (titleLabel.height - indicator.height) / 2 }
                contentItem: Column {
                    leftPadding: 32
                    spacing: 2
                    Label { id: titleLabel; text: modelData.title }
                    Label {
                        width: dialog.availableWidth - 40
                        text: modelData.detail
                        opacity: 0.65
                        font.pixelSize: 12
                        wrapMode: Text.WordWrap
                    }
                }
            }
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
