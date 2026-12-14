import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// First run: what Cortland is, which agents it can connect to, the desktop
// pieces that apply here, and how to start. Every step can be skipped, and
// nothing changes on disk until the person ticks an agent and presses
// Connect; desktop pieces are only pointed at (Preferences → Integrations
// sets them up). Esc, or Skip setup, closes it at any step with nothing
// changed. Reopened from the palette ("Show First-Run Setup") or
// Preferences → General.
//
// It never says whether an agent is signed in: Cortland can't know, and it
// never runs an agent's CLI to find out. What it shows is what
// AgentInstaller can see, as three facts: the CLI on PATH (`onPath`), the
// agent's settings folder (`detected`) and Cortland's hooks in it
// (`installed`), with AgentInstaller's `guidance` for what to do next.
Dialog {
    id: dialog
    modal: true
    padding: 0
    topPadding: 0
    closePolicy: Popup.CloseOnEscape
    Material.roundedScale: appTheme.radius
    implicitWidth: Math.min(620, parent ? parent.width - 48 : 620)
    implicitHeight: Math.min(600, parent ? parent.height - 48 : 600)
    background: Rectangle {
        color: dialog.Material.dialogColor
        radius: Math.min(10, appTheme.radius)
        border.color: appTheme.surface0
    }

    // Preferences' page to show: "agents" or "integrations".
    signal openPreferences(string page)
    signal openFiles()
    signal recallSession()
    // `command` is the agent's own CLI, with no prompt: nothing is sent.
    signal startAgent(string command)
    // The flow was put away: `finished` when the person reached the end.
    signal dismissed(bool finished)

    // The commands Start runs, by AgentInstaller id.
    readonly property var agentCommands: ({ claude: "claude", codex: "codex", pi: "pi", agy: "agy" })
    // What Connect changes, by AgentInstaller id (agentinstaller.cpp).
    readonly property var agentChanges: ({
        claude: qsTr("Adds hooks to ~/.claude/settings.json and the cortland-panes skill to ~/.claude/skills."),
        codex: qsTr("Adds hooks to ~/.codex/config.toml (turning on its hooks feature) and the cortland-panes skill to ~/.codex/skills."),
        pi: qsTr("Adds the extension ~/.pi/agent/extensions/cortland-status.ts and the cortland-panes skill to ~/.pi/agent/skills."),
        agy: qsTr("Adds hooks to ~/.gemini/config/hooks.json and the cortland-panes skill to ~/.gemini/config/skills.")
    })

    readonly property var steps: integrations.anyAvailable ? ["welcome", "agents", "desktop", "start"]
                                                           : ["welcome", "agents", "start"]
    property int step: 0
    readonly property string stepName: steps[Math.min(step, steps.length - 1)]
    readonly property bool lastStep: step >= steps.length - 1

    // AgentInstaller.agents reads the disk on every read; Check again
    // re-reads it for an agent installed while this is open.
    property var agents: []
    // id -> ticked for Connect. Nothing is ticked until the person ticks it.
    property var chosen: ({})
    // id -> { ok, error } from this run's Connect or Retry.
    property var results: ({})
    property bool finishing: false

    function reloadAgents() {
        integrations.refresh()
        dialog.agents = agentInstaller.agents
    }
    function chosenIds() {
        const out = []
        for (const a of dialog.agents)
            if (a.detected && !a.installed && dialog.chosen[a.id]) out.push(a.id)
        return out
    }
    function setChosen(id, on) {
        const c = Object.assign({}, dialog.chosen)
        c[id] = on
        dialog.chosen = c
    }
    // Installs each one in turn; one failing doesn't stop the others.
    function connect(ids) {
        const r = Object.assign({}, dialog.results)
        for (const id of ids) {
            const ok = agentInstaller.install(id)
            r[id] = { ok: ok, error: ok ? "" : agentInstaller.lastError }
        }
        dialog.results = r
        dialog.chosen = ({})
        reloadAgents()
    }
    // Start offers these: on PATH (including one that hasn't run yet, which
    // is the next step for it), or detected as before, for an installation
    // that isn't on Cortland's PATH but is in the shell's.
    function startableAgents() { return dialog.agents.filter(a => a.onPath || a.detected) }

    function show() {
        step = 0
        chosen = ({})
        results = ({})
        finishing = false
        reloadAgents()
        open()
    }
    function goTo(i) {
        step = Math.max(0, Math.min(steps.length - 1, i))
        scroll.contentItem.contentY = 0
        Qt.callLater(focusStep)
    }
    function focusStep() {
        const first = stepFirst[stepName]
        if (first) first.forceActiveFocus(Qt.TabFocusReason)
        else nextButton.forceActiveFocus(Qt.TabFocusReason)
    }
    readonly property var stepFirst: ({ welcome: null, agents: null, desktop: prefsIntegrationsButton, start: filesButton })
    function finish() {
        finishing = true
        close()
    }

    onOpened: Qt.callLater(focusStep)
    onClosed: dismissed(finishing)

    // An agent connected elsewhere meanwhile (Preferences → Agents, opened
    // from here) shows as connected here at once.
    Connections {
        target: agentInstaller
        enabled: dialog.opened
        function onChanged() { dialog.agents = agentInstaller.agents }
    }

    // A button that Enter presses too, drawn like the quit dialog's
    // (Main.qml QuitButton): `primary` is filled with the theme's accent, for
    // the step's way forward; a ring shows keyboard focus.
    component KeyButton: Button {
        id: kb
        property bool primary: false
        flat: true
        leftPadding: 14
        rightPadding: 14
        contentItem: Text {
            text: kb.text
            font: kb.font
            color: kb.primary ? appTheme.accentForeground : appTheme.foreground
            opacity: kb.enabled ? 1 : 0.45
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
        background: Rectangle {
            implicitHeight: 36
            radius: Math.min(6, appTheme.radius)
            color: kb.primary ? appTheme.accent : kb.hovered || kb.down ? appTheme.surface0 : "transparent"
            border.width: kb.visualFocus ? 2 : (kb.primary ? 0 : 1)
            border.color: kb.visualFocus ? (kb.primary ? appTheme.foreground : appTheme.accent) : appTheme.surface0
        }
        Keys.onReturnPressed: kb.clicked()
        Keys.onEnterPressed: kb.clicked()
    }
    component Heading: Label {
        Layout.fillWidth: true
        font.pixelSize: 18
        font.weight: Font.DemiBold
        wrapMode: Text.WordWrap
    }
    component Body: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        opacity: 0.8
        font.pixelSize: 13
        lineHeight: 1.15
    }
    // A fact about an agent: a dot and a word, in the theme's colors.
    component Fact: RowLayout {
        property string text
        property color tone: appTheme.overlay0
        spacing: 6
        Rectangle { implicitWidth: 7; implicitHeight: 7; radius: 3.5; color: parent.tone }
        Label { text: parent.text; font.pixelSize: 12; opacity: 0.85 }
    }

    contentItem: ColumnLayout {
        spacing: 0

        // Step indicator.
        RowLayout {
            Layout.fillWidth: true
            Layout.leftMargin: 24
            Layout.rightMargin: 24
            Layout.topMargin: 18
            spacing: 6
            Repeater {
                model: dialog.steps.length
                delegate: Rectangle {
                    required property int index
                    implicitWidth: index === dialog.step ? 22 : 8
                    implicitHeight: 8
                    radius: 4
                    color: index <= dialog.step ? appTheme.accent : appTheme.surface1
                    Behavior on implicitWidth { NumberAnimation { duration: 120 } }
                }
            }
            Item { Layout.fillWidth: true }
            Label {
                text: qsTr("Step %1 of %2").arg(dialog.step + 1).arg(dialog.steps.length)
                font.pixelSize: 12
                opacity: 0.6
            }
        }

        ScrollView {
            id: scroll
            objectName: "onboardingScroll"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.topMargin: 12
            contentWidth: availableWidth
            contentHeight: pages.height
            clip: true

            StackLayout {
                id: pages
                x: 24
                width: scroll.availableWidth - 48
                // By name: without the Desktop step, step 2 is Start (child 3).
                currentIndex: ["welcome", "agents", "desktop", "start"].indexOf(dialog.stepName)
                // The current step's own height, not the tallest step's, with
                // room below its last row.
                height: children[currentIndex] ? children[currentIndex].implicitHeight + 24 : 0

                // --- Welcome ---------------------------------------------------------------
                ColumnLayout {
                    spacing: 12
                    Heading { text: qsTr("Welcome to Cortland") }
                    Body { text: qsTr("A terminal for working with coding agents. It runs your shell as it is, and shows what each agent is doing: working, waiting for you, or done.") }
                    Body { text: qsTr("This takes a minute. Nothing changes on your machine unless you choose it on the next pages.") }
                    Repeater {
                        model: [
                            { title: qsTr("Connect your agents"), detail: qsTr("See which agents are here and, if you want, add Cortland's hooks to them.") },
                            { title: qsTr("Fit it into your desktop"), detail: qsTr("The bar, keybinding and default-terminal options that apply here."), desktop: true },
                            { title: qsTr("Start working"), detail: qsTr("Open a project, recall a session, or start an agent.") }
                        ].filter(i => !i.desktop || integrations.anyAvailable)
                        delegate: RowLayout {
                            required property var modelData
                            required property int index
                            Layout.fillWidth: true
                            spacing: 12
                            Rectangle {
                                Layout.alignment: Qt.AlignTop
                                implicitWidth: 24
                                implicitHeight: 24
                                radius: 12
                                color: appTheme.surface0
                                Label { anchors.centerIn: parent; text: index + 1; font.pixelSize: 12 }
                            }
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 1
                                Label { text: modelData.title; font.weight: Font.Medium }
                                Label { text: modelData.detail; font.pixelSize: 12; opacity: 0.7; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                            }
                        }
                    }
                    Body {
                        text: qsTr("Skip setup leaves everything as it is and gives you a terminal. You can come back here any time from the command palette (Ctrl+Shift+P, \"Show First-Run Setup\") or Preferences → General.")
                        opacity: 0.6
                    }
                }

                // --- Agents ----------------------------------------------------------------
                ColumnLayout {
                    spacing: 10
                    Heading { text: qsTr("Connect your agents") }
                    Body { text: qsTr("Connecting adds Cortland's hooks to an agent's own settings, so its state, context use and cost show up live, and its file edits can go through Cortland for review. The hooks do nothing while Cortland isn't running.") }
                    Body {
                        text: qsTr("Cortland looks for three things without running anything: the agent's command on PATH, its settings folder, and Cortland's hooks in that folder. Whether you're signed in is up to the agent: it asks when you start it.")
                        opacity: 0.6
                    }

                    Repeater {
                        model: dialog.agents
                        delegate: Rectangle {
                            id: agentRow
                            required property var modelData
                            readonly property var result: dialog.results[modelData.id]
                            readonly property bool connectable: modelData.detected && !modelData.installed
                            Layout.fillWidth: true
                            implicitHeight: agentCol.implicitHeight + 20
                            radius: Math.min(8, appTheme.radius)
                            color: appTheme.mantle
                            border.color: agentCheck.checked ? appTheme.accent : appTheme.surface0
                            ColumnLayout {
                                id: agentCol
                                x: 12
                                y: 10
                                width: parent.width - 24
                                spacing: 4
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 8
                                    CheckBox {
                                        id: agentCheck
                                        objectName: "onboardingCheck-" + agentRow.modelData.id
                                        visible: agentRow.connectable
                                        checked: !!dialog.chosen[agentRow.modelData.id]
                                        onToggled: dialog.setChosen(agentRow.modelData.id, checked)
                                        // Through `chosen` only: assigning `checked` here would end its binding.
                                        Keys.onReturnPressed: dialog.setChosen(agentRow.modelData.id, !checked)
                                        Keys.onEnterPressed: dialog.setChosen(agentRow.modelData.id, !checked)
                                        Accessible.name: qsTr("Connect %1").arg(agentRow.modelData.name)
                                        leftPadding: 0
                                        topPadding: 0
                                        bottomPadding: 0
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        text: agentRow.modelData.name
                                        font.weight: Font.Medium
                                        elide: Text.ElideRight
                                    }
                                }
                                // CLI, settings, hooks: each its own fact. A
                                // folder without the CLI is amber: left over,
                                // or an installation off PATH.
                                Flow {
                                    Layout.fillWidth: true
                                    spacing: 14
                                    Fact {
                                        objectName: "onboardingCli-" + agentRow.modelData.id
                                        text: agentRow.modelData.onPath ? qsTr("%1 on PATH").arg(agentRow.modelData.command)
                                                                        : qsTr("No %1 on PATH").arg(agentRow.modelData.command)
                                        tone: agentRow.modelData.onPath ? appTheme.success : appTheme.overlay0
                                    }
                                    Fact {
                                        text: agentRow.modelData.detected ? qsTr("Settings in %1").arg(agentRow.modelData.configDir)
                                                                          : qsTr("No %1 yet").arg(agentRow.modelData.configDir)
                                        tone: !agentRow.modelData.detected ? appTheme.overlay0
                                              : agentRow.modelData.onPath ? appTheme.success : appTheme.warning
                                    }
                                    Fact {
                                        text: agentRow.modelData.installed ? qsTr("Hooks connected") : qsTr("Hooks not connected")
                                        tone: agentRow.modelData.installed ? appTheme.success : appTheme.overlay0
                                    }
                                }
                                Label {
                                    objectName: "onboardingGuidance-" + agentRow.modelData.id
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    font.pixelSize: 12
                                    opacity: 0.7
                                    visible: !(agentRow.result && agentRow.result.ok)
                                    // Connected: nothing to do. Connectable
                                    // with its CLI here: what Connect changes.
                                    // Anything else (missing, never launched,
                                    // left over): AgentInstaller's guidance.
                                    text: agentRow.modelData.status === "connected"
                                          ? qsTr("Already connected; nothing to do. Preferences → Agents can reinstall it.")
                                          : agentRow.modelData.status === "ready"
                                            ? (dialog.agentChanges[agentRow.modelData.id] || "")
                                            : (agentRow.modelData.guidance || "")
                                              + (agentRow.modelData.status === "missing" ? " " + qsTr("Skipping it is fine.") : "")
                                }
                                RowLayout {
                                    visible: !!agentRow.result && !agentRow.result.ok
                                    Layout.fillWidth: true
                                    spacing: 8
                                    Label {
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        font.pixelSize: 12
                                        color: appTheme.error
                                        text: agentRow.result && agentRow.result.error.length > 0
                                              ? agentRow.result.error : qsTr("Couldn't connect %1.").arg(agentRow.modelData.name)
                                    }
                                    KeyButton {
                                        flat: true
                                        text: qsTr("Retry")
                                        onClicked: dialog.connect([agentRow.modelData.id])
                                    }
                                }
                                Label {
                                    visible: !!agentRow.result && agentRow.result.ok
                                    font.pixelSize: 12
                                    color: appTheme.success
                                    text: qsTr("Connected. Agents started from now on report to Cortland; one already running picks it up when restarted.")
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                }
                            }
                        }
                    }

                    Body {
                        visible: dialog.agents.length > 0 && dialog.startableAgents().length === 0
                        text: qsTr("No supported agent was found. Cortland works as a plain terminal without one; install Claude Code, Codex, Pi or Antigravity whenever you like, then come back here or to Preferences → Agents.")
                    }
                    Body {
                        visible: dialog.chosenIds().length > 0
                        text: qsTr("Connect also copies Cortland's helper commands (cortland-ctl and the hook scripts) into ~/.local/bin. Existing settings are kept; only Cortland's entries are added.")
                        opacity: 0.6
                    }
                }

                // --- Desktop ---------------------------------------------------------------
                ColumnLayout {
                    spacing: 10
                    Heading { text: qsTr("Fit it into your desktop") }
                    Body { text: qsTr("Optional pieces that apply on this machine. Each is set up in Preferences → Integrations, only when you ask; nothing here changes your desktop.") }
                    Repeater {
                        model: [
                            { on: integrations.omarchyShell, title: qsTr("Omarchy bar widget"),
                              detail: qsTr("Agents that need you, in the bar."),
                              state: integrations.barWidgetInstalled ? qsTr("Added") : qsTr("Not added") },
                            { on: integrations.waybar && !integrations.omarchyShell, title: qsTr("Waybar module"),
                              detail: qsTr("A module to copy into your Waybar config."), state: "" },
                            { on: integrations.hyprland, title: qsTr("Hyprland keybinding"),
                              detail: qsTr("Jump to the agent that needs you from any workspace."), state: "" },
                            { on: integrations.terminalChooser, title: qsTr("Default terminal"),
                              detail: qsTr("Open Cortland with Super+Return."),
                              state: integrations.isDefaultTerminal ? qsTr("Cortland is the default") : qsTr("Not the default") }
                        ].filter(i => i.on)
                        delegate: RowLayout {
                            required property var modelData
                            Layout.fillWidth: true
                            spacing: 10
                            ColumnLayout {
                                Layout.fillWidth: true
                                spacing: 1
                                Label { text: modelData.title; font.weight: Font.Medium }
                                Label { text: modelData.detail; font.pixelSize: 12; opacity: 0.7; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                            }
                            Label { visible: modelData.state.length > 0; text: modelData.state; font.pixelSize: 12; opacity: 0.6 }
                        }
                    }
                    KeyButton {
                        id: prefsIntegrationsButton
                        Layout.topMargin: 4
                        text: qsTr("Open Preferences → Integrations…")
                        onClicked: dialog.openPreferences("integrations")
                    }
                }

                // --- Start -----------------------------------------------------------------
                ColumnLayout {
                    spacing: 10
                    Heading { text: qsTr("Start working") }
                    Body { text: qsTr("Your terminal is ready behind this window. A few ways in:") }
                    RowLayout {
                        spacing: 8
                        KeyButton {
                            id: filesButton
                            text: qsTr("Open a project…")
                            onClicked: { dialog.finish(); dialog.openFiles() }
                        }
                        Label { text: qsTr("Files panel (Ctrl+Shift+E): browse to a folder and open a terminal there."); font.pixelSize: 12; opacity: 0.7; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    }
                    RowLayout {
                        spacing: 8
                        KeyButton {
                            text: qsTr("Recall a session…")
                            onClicked: { dialog.finish(); dialog.recallSession() }
                        }
                        Label { text: qsTr("Pick up an earlier agent conversation (Ctrl+Shift+S)."); font.pixelSize: 12; opacity: 0.7; wrapMode: Text.WordWrap; Layout.fillWidth: true }
                    }
                    Label {
                        Layout.topMargin: 6
                        visible: dialog.startableAgents().length > 0
                        text: qsTr("Start an agent in a new tab")
                        font.weight: Font.Medium
                    }
                    Flow {
                        Layout.fillWidth: true
                        spacing: 8
                        Repeater {
                            model: dialog.startableAgents()
                            delegate: KeyButton {
                                required property var modelData
                                text: modelData.name
                                onClicked: { dialog.finish(); dialog.startAgent(dialog.agentCommands[modelData.id] || modelData.id) }
                            }
                        }
                    }
                    Body {
                        visible: dialog.startableAgents().length > 0
                        text: qsTr("It opens the agent's own prompt and sends nothing: no request is made until you type one.")
                        opacity: 0.6
                    }
                }
            }
        }

        // The Agents step's actions, outside the scroll so they stay in
        // view however many results and errors the step shows.
        RowLayout {
            visible: dialog.stepName === "agents"
            Layout.fillWidth: true
            Layout.leftMargin: 24
            Layout.rightMargin: 24
            Layout.topMargin: 6
            Layout.bottomMargin: 10
            spacing: 8
            KeyButton {
                id: connectButton
                primary: enabled
                enabled: dialog.chosenIds().length > 0
                text: dialog.chosenIds().length > 1 ? qsTr("Connect %1 agents").arg(dialog.chosenIds().length)
                                                    : qsTr("Connect")
                onClicked: dialog.connect(dialog.chosenIds())
            }
            KeyButton {
                flat: true
                text: qsTr("Check again")
                onClicked: dialog.reloadAgents()
            }
            KeyButton {
                flat: true
                text: qsTr("Agent preferences…")
                onClicked: dialog.openPreferences("agents")
            }
        }

        // Footer: Skip / Back / Next.
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: appTheme.surface0
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.margins: 12
            Layout.leftMargin: 18
            Layout.rightMargin: 18
            spacing: 6
            KeyButton {
                id: skipButton
                visible: !dialog.lastStep
                text: qsTr("Skip setup")
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Close this with nothing changed (Esc)")
                onClicked: dialog.close()
            }
            Item { Layout.fillWidth: true }
            KeyButton {
                flat: true
                visible: dialog.step > 0
                text: qsTr("Back")
                onClicked: dialog.goTo(dialog.step - 1)
            }
            KeyButton {
                id: nextButton
                primary: true
                text: dialog.lastStep ? qsTr("Done") : dialog.step === 0 ? qsTr("Get started") : qsTr("Next")
                onClicked: dialog.lastStep ? dialog.finish() : dialog.goTo(dialog.step + 1)
            }
        }
    }
}
