import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// First run, as a guided checklist. Welcome says what's about to happen;
// Setup works down a short list, one item at a time, so someone who has
// never seen Cortland can't miss a step:
//
//   1. Find your coding agents  (spins, then lists what it found)
//   2. Install their hooks      (an Install button per agent; each turns
//                                green, or is skipped)
//   3. You're set
//
// then Start working offers a way in. Desktop extras (bar widget,
// keybinding, default terminal) aren't part of it: they're opt-in, in
// Preferences → Integrations. Nothing changes on disk until the person
// presses Install. Esc, or Skip setup, closes it at any point. Reopened from
// the palette ("Show First-Run Setup") or Preferences → General.
//
// Finding agents is an instant file read; it spins for a moment anyway so
// the person sees what is being looked at.
//
// It never says whether an agent is signed in: Cortland can't know, and it
// never runs an agent's CLI to find out. An agent installed but never run
// has no settings folder yet; Install creates its settings file with the
// hooks in it, as a person could by hand.
Dialog {
    id: dialog
    modal: true
    padding: 0
    topPadding: 0
    closePolicy: Popup.CloseOnEscape
    Material.roundedScale: appTheme.radius
    implicitWidth: Math.min(760, parent ? parent.width - 64 : 760)
    // As tall as the page needs (the checklist grows as it goes), up to
    // the window.
    implicitHeight: Math.min(parent ? parent.height - 64 : 780, pages.height + 150)
    Behavior on implicitHeight { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
    // A dark dim over the terminal, in every theme.
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.5) }
    background: Rectangle {
        color: dialog.Material.dialogColor
        radius: Math.min(10, appTheme.radius)
        border.color: appTheme.surface0
    }

    // Preferences' page to show: "general", "terminal", "agents" or
    // "integrations".
    signal openPreferences(string page)
    signal openFiles()
    signal recallSession()
    signal openQueue()
    // `command` is the agent's own CLI, with no prompt: nothing is sent.
    signal startAgent(string command)
    // The flow was put away: `finished` when the person reached the end.
    signal dismissed(bool finished)

    // The commands Start runs, by AgentInstaller id.
    readonly property var agentCommands: ({ claude: "claude", codex: "codex", pi: "pi", agy: "agy", grok: "grok" })
    // What Install changes, by AgentInstaller id (agentinstaller.cpp). The
    // delegate and second-opinion skills are named only while [skills] has
    // them on.
    readonly property string skillNames: ["cortland-panes", "cortland-queue"]
        .concat(agentInstaller.delegateSkillEnabled ? ["delegate"] : [],
                agentInstaller.secondOpinionSkillEnabled ? ["second-opinion"] : [])
        .join(", ")
    readonly property var agentChanges: ({
        claude: qsTr("Adds hooks to ~/.claude/settings.json and Cortland's skills (%1) to ~/.claude/skills.").arg(skillNames),
        codex: qsTr("Adds hooks to ~/.codex/config.toml (turning on its hooks feature) and Cortland's skills (%1) to ~/.codex/skills.").arg(skillNames),
        pi: qsTr("Adds the extension ~/.pi/agent/extensions/cortland-status.ts and Cortland's skills (%1) to ~/.pi/agent/skills.").arg(skillNames),
        agy: qsTr("Adds hooks to ~/.gemini/config/hooks.json and Cortland's skills (%1) to ~/.gemini/config/skills.").arg(skillNames),
        grok: qsTr("Adds hooks in a file of their own, ~/.grok/hooks/cortland.json, and Cortland's skills (%1) to ~/.grok/skills.").arg(skillNames)
    })

    readonly property var steps: ["welcome", "setup", "start"]
    property int step: 0
    readonly property string stepName: steps[Math.min(step, steps.length - 1)]
    readonly property bool lastStep: step >= steps.length - 1

    // --- The checklist ---------------------------------------------------------
    // Its items, in order: find, hooks, ready.
    property var stages: []
    // The item being worked on; the ones before it are finished.
    property int stage: 0
    readonly property string stageName: stages[stage] || ""
    // An automatic check is spinning.
    property bool checking: false
    // How long each automatic check spins before it shows what it found.
    property int checkMs: 900
    readonly property bool setupDone: stageName === "ready"

    // AgentInstaller.agents reads the disk on every read.
    property var agents: []
    // id -> true, for agents the person passed over.
    property var agentSkipped: ({})
    // id -> { ok, error } from this run's Install or Retry.
    property var results: ({})
    property bool finishing: false

    function tint(c, a) { return Qt.rgba(c.r, c.g, c.b, a) }

    function reloadAgents() {
        dialog.agents = agentInstaller.agents
    }
    // The agents worth a row in Install: here in some form. One that isn't
    // installed at all is only named in the Find result.
    function presentAgents() { return dialog.agents.filter(a => a.onPath || a.detected || a.installed) }
    function missingAgents() { return dialog.agents.filter(a => !(a.onPath || a.detected || a.installed)) }
    // A row in Install: done (hooks in), skipped, error (this run's Install
    // failed) or ready (Install is offered).
    function agentState(a) {
        if (a.installed) return "done"
        if (dialog.agentSkipped[a.id]) return "skipped"
        const r = dialog.results[a.id]
        if (r && !r.ok) return "error"
        return "ready"
    }
    function connectableIds() { return presentAgents().filter(a => agentState(a) === "ready").map(a => a.id) }
    // Start offers these: on PATH, or with a settings folder (an
    // installation that isn't on Cortland's PATH but is in the shell's).
    function startableAgents() { return dialog.agents.filter(a => a.onPath || a.detected) }

    function connect(ids) {
        const r = Object.assign({}, dialog.results)
        for (const id of ids) {
            const ok = agentInstaller.install(id)
            r[id] = { ok: ok, error: ok ? "" : agentInstaller.lastError }
        }
        dialog.results = r
        dialog.agents = agentInstaller.agents
    }
    function skipAgent(id) {
        const s = Object.assign({}, dialog.agentSkipped)
        s[id] = true
        dialog.agentSkipped = s
    }

    // An item's mark: pending, running (an automatic check), active (waiting
    // on the person), done.
    function stageState(i) {
        if (i < dialog.stage || (i === dialog.stage && dialog.setupDone)) return "done"
        if (i === dialog.stage) return dialog.checking ? "running" : "active"
        return "pending"
    }
    function beginStage(i) {
        dialog.stage = Math.min(i, dialog.stages.length - 1)
        const name = dialog.stageName
        if (name === "find") {
            dialog.checking = true
            checkTimer.restart()
        } else {
            dialog.checking = false
        }
        Qt.callLater(dialog.scrollToStage)
    }
    function scrollToStage() {
        const row = stageRepeater.itemAt(dialog.stage)
        const flick = scroll.contentItem
        if (!row || !flick) return
        const y = row.mapToItem(pages, 0, 0).y
        if (y + row.height > flick.contentY + flick.height || y < flick.contentY)
            flick.contentY = Math.max(0, Math.min(y - 12, flick.contentHeight - flick.height))
    }
    // On from the item the person is on: what's left undone there is skipped.
    function advance() {
        if (dialog.stageName === "hooks")
            for (const a of presentAgents()) if (agentState(a) !== "done") skipAgent(a.id)
        beginStage(dialog.stage + 1)
    }
    Timer {
        id: checkTimer
        interval: dialog.checkMs
        onTriggered: {
            if (dialog.stageName === "find") dialog.reloadAgents()
            dialog.checking = false
            // Found it: on to the next item after a beat, so the tick shows.
            advanceTimer.restart()
        }
    }
    Timer { id: advanceTimer; interval: 450; onTriggered: dialog.advance() }
    // Every agent installed or skipped: that item is finished, so the list
    // moves on by itself instead of leaving it looking unfinished.
    readonly property bool hooksHandled: stageName === "hooks"
        && presentAgents().every(a => ["done", "skipped"].includes(agentState(a)))
    onHooksHandledChanged: if (hooksHandled && opened) hooksDoneTimer.restart()
    Timer { id: hooksDoneTimer; interval: 700; onTriggered: if (dialog.hooksHandled) dialog.advance() }
    function show() {
        checkTimer.stop()
        advanceTimer.stop()
        step = 0
        stage = 0
        checking = false
        agentSkipped = ({})
        results = ({})
        finishing = false
        stages = ["find", "hooks", "ready"]
        reloadAgents()
        open()
    }
    property bool started: false
    onAboutToShow: started = false
    function goTo(i) {
        step = Math.max(0, Math.min(steps.length - 1, i))
        scroll.contentItem.contentY = 0
        // The checklist starts the first time it's reached, not on Back.
        if (stepName === "setup" && !started) {
            started = true
            beginStage(0)
        }
        Qt.callLater(focusStep)
    }
    function focusStep() {
        if (stepName === "start") fontButton.forceActiveFocus(Qt.TabFocusReason)
        else nextButton.forceActiveFocus(Qt.TabFocusReason)
    }
    function finish() {
        finishing = true
        close()
    }

    onOpened: Qt.callLater(focusStep)
    onClosed: {
        checkTimer.stop()
        advanceTimer.stop()
        hooksDoneTimer.stop()
        dismissed(finishing)
    }

    // An agent connected elsewhere meanwhile (Preferences → Agents) shows as
    // connected here at once.
    Connections {
        target: agentInstaller
        enabled: dialog.opened
        function onChanged() { dialog.agents = agentInstaller.agents }
    }

    // A button that Enter presses too, drawn like the quit dialog's
    // (Main.qml QuitButton): `primary` is filled with the theme's accent, for
    // the way forward; a ring shows keyboard focus.
    component KeyButton: Button {
        id: kb
        property bool primary: false
        flat: true
        leftPadding: 14
        rightPadding: 14
        contentItem: Text {
            text: kb.text
            font: kb.font
            color: kb.primary && kb.enabled ? appTheme.accentForeground : appTheme.foreground
            opacity: kb.enabled ? 1 : 0.5
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
        background: Rectangle {
            implicitHeight: 34
            radius: Math.min(6, appTheme.radius)
            color: kb.primary ? (kb.enabled ? appTheme.accent : appTheme.surface0)
                              : kb.hovered || kb.down ? appTheme.surface0 : "transparent"
            border.width: kb.visualFocus ? 2 : (kb.primary ? 0 : 1)
            border.color: kb.visualFocus ? (kb.primary ? appTheme.foreground : appTheme.accent) : appTheme.surface0
        }
        Keys.onReturnPressed: kb.clicked()
        Keys.onEnterPressed: kb.clicked()
    }
    component Heading: Label {
        Layout.fillWidth: true
        font.pixelSize: 20
        font.weight: Font.DemiBold
        wrapMode: Text.WordWrap
    }
    component Body: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        opacity: 0.85
        font.pixelSize: 13
        lineHeight: 1.15
    }
    component Note: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        font.pixelSize: 12
        opacity: 0.65
        lineHeight: 1.1
    }
    // An arc going round, in the accent.
    component Spinner: Item {
        id: spin
        implicitWidth: 20
        implicitHeight: 20
        Rectangle {
            anchors.fill: parent
            radius: width / 2
            color: "transparent"
            border.width: 2
            border.color: appTheme.surface1
        }
        Canvas {
            id: arc
            anchors.fill: parent
            property color tone: appTheme.accent
            onToneChanged: requestPaint()
            onPaint: {
                const ctx = getContext("2d")
                ctx.reset()
                ctx.lineWidth = 2
                ctx.lineCap = "round"
                ctx.strokeStyle = tone
                ctx.beginPath()
                ctx.arc(width / 2, height / 2, width / 2 - 1, -Math.PI / 2, Math.PI / 4)
                ctx.stroke()
            }
        }
        RotationAnimator on rotation {
            from: 0
            to: 360
            duration: 900
            loops: Animation.Infinite
            running: spin.visible
        }
    }
    // A mark: pending (an empty ring), running (spinning: Cortland is
    // working), active (an accent ring with a dot: the person's turn),
    // done (a green tick), skipped (a dash), error (!).
    component StatusMark: Item {
        id: sm
        property string mark: "pending"
        property bool large: false
        readonly property bool spinning: mark === "running"
        implicitWidth: large ? 24 : 20
        implicitHeight: implicitWidth
        Spinner {
            anchors.fill: parent
            visible: sm.spinning
        }
        Rectangle {
            anchors.fill: parent
            radius: width / 2
            visible: !sm.spinning
            color: sm.mark === "done" ? appTheme.success
                 : sm.mark === "error" ? appTheme.error : "transparent"
            border.width: sm.mark === "done" || sm.mark === "error" ? 0 : 2
            border.color: sm.mark === "active" ? appTheme.accent : appTheme.surface1
            Rectangle {
                anchors.centerIn: parent
                visible: sm.mark === "active"
                width: parent.width * 0.36
                height: width
                radius: width / 2
                color: appTheme.accent
            }
            scale: sm.mark === "done" ? 1 : 0.92
            Behavior on scale { NumberAnimation { duration: 200; easing.type: Easing.OutBack } }
            Behavior on color { ColorAnimation { duration: 200 } }
            Text {
                anchors.centerIn: parent
                text: sm.mark === "done" ? "✓" : sm.mark === "error" ? "!" : sm.mark === "skipped" ? "–" : ""
                color: sm.mark === "done" || sm.mark === "error" ? appTheme.crust : appTheme.overlay0
                font.pixelSize: sm.large ? 14 : 12
                font.bold: true
            }
        }
    }

    contentItem: ColumnLayout {
        spacing: 0

        // Step indicator.
        RowLayout {
            Layout.fillWidth: true
            Layout.leftMargin: 28
            Layout.rightMargin: 28
            Layout.topMargin: 20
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
            Layout.topMargin: 14
            contentWidth: availableWidth
            contentHeight: pages.height
            clip: true

            StackLayout {
                id: pages
                x: 28
                width: scroll.availableWidth - 56
                currentIndex: dialog.step
                height: children[currentIndex] ? children[currentIndex].implicitHeight + 24 : 0

                // --- Welcome ---------------------------------------------------------------
                ColumnLayout {
                    spacing: 14
                    Heading { text: qsTr("Welcome to Cortland") }
                    Body { text: qsTr("A terminal for working with coding agents. It runs your shell as it is, and shows what each agent is doing: working, waiting for you, or done.") }
                    Body { text: qsTr("Next, Cortland sets itself up with you:") }
                    Repeater {
                        model: [
                            { title: qsTr("Find your coding agents"), detail: qsTr("Claude Code, Codex, Pi, Antigravity and Grok.") },
                            { title: qsTr("Install their hooks"), detail: qsTr("So Cortland can show when each one is working, waiting for you, or done.") }
                        ]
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
                                Label { text: modelData.title; font.weight: Font.Medium; font.pixelSize: 14 }
                                Note { text: modelData.detail }
                            }
                        }
                    }
                    Body { text: qsTr("Nothing changes on your machine until you press Install. It takes about a minute.") }
                    Note { text: qsTr("Skip setup leaves everything as it is. You can come back here any time from the command palette (Ctrl+Shift+P, \"Show First-Run Setup\") or Preferences → General.") }
                }

                // --- Setup: the checklist --------------------------------------------------
                ColumnLayout {
                    spacing: 6
                    Heading {
                        text: dialog.setupDone ? qsTr("Cortland is set up") : qsTr("Setting up Cortland")
                        Layout.bottomMargin: 8
                    }
                    Repeater {
                        id: stageRepeater
                        model: dialog.stages
                        delegate: Rectangle {
                            id: stageRow
                            required property string modelData
                            required property int index
                            readonly property string mark: dialog.stageState(index)
                            readonly property bool current: index === dialog.stage && !dialog.setupDone
                            objectName: "onboardingStage-" + modelData
                            Layout.fillWidth: true
                            implicitHeight: stageCol.implicitHeight + 28
                            radius: Math.min(8, appTheme.radius)
                            color: current ? appTheme.mantle : "transparent"
                            border.color: current ? appTheme.surface1 : "transparent"
                            opacity: mark === "pending" ? 0.45 : 1
                            Behavior on opacity { NumberAnimation { duration: 200 } }

                            RowLayout {
                                id: stageCol
                                x: 14
                                y: 14
                                width: parent.width - 28
                                spacing: 14
                                StatusMark {
                                    Layout.alignment: Qt.AlignTop
                                    large: true
                                    mark: stageRow.mark
                                }
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 6
                                    Label {
                                        Layout.fillWidth: true
                                        font.pixelSize: 15
                                        font.weight: Font.DemiBold
                                        wrapMode: Text.WordWrap
                                        text: ({
                                            find: stageRow.mark === "running" ? qsTr("Looking for coding agents…") : qsTr("Find your coding agents"),
                                            hooks: qsTr("Install their hooks"),
                                            ready: qsTr("You're set")
                                        })[stageRow.modelData] || ""
                                    }
                                    Loader {
                                        Layout.fillWidth: true
                                        active: stageRow.mark !== "pending" && stageRow.mark !== "running"
                                        visible: active
                                        sourceComponent: ({
                                            find: findResult, hooks: hooksBody, ready: readyBody
                                        })[stageRow.modelData]
                                    }
                                }
                            }
                        }
                    }
                }

                // --- Start -----------------------------------------------------------------
                ColumnLayout {
                    spacing: 10
                    Heading { text: qsTr("Make it yours") }
                    Body { text: qsTr("Cortland starts with plain defaults. Set the font, text size and spacing to your liking. Changes apply as you make them; close Preferences to come back here.") }
                    Flow {
                        Layout.fillWidth: true
                        spacing: 8
                        KeyButton {
                            id: fontButton
                            objectName: "onboardingFont"
                            text: qsTr("Font and text size…")
                            onClicked: dialog.openPreferences("terminal")
                        }
                        KeyButton {
                            text: qsTr("Interface size and opacity…")
                            onClicked: dialog.openPreferences("general")
                        }
                    }
                    GridLayout {
                        Layout.fillWidth: true
                        columns: 2
                        columnSpacing: 14
                        rowSpacing: 2
                        Repeater {
                            model: ["Ctrl+,", "Ctrl+=  Ctrl+-  Ctrl+0", "Ctrl+Shift+K", "Ctrl+Shift+P"]
                            delegate: Item {
                                required property var modelData
                                required property int index
                                Layout.row: index
                                Layout.column: 0
                                implicitWidth: keyLabel.implicitWidth + 12
                                implicitHeight: keyLabel.implicitHeight + 6
                                Rectangle {
                                    anchors.fill: parent
                                    radius: 4
                                    color: appTheme.surface0
                                }
                                Label {
                                    id: keyLabel
                                    anchors.centerIn: parent
                                    text: modelData
                                    font.pixelSize: 12
                                    font.family: "monospace"
                                }
                            }
                        }
                        Repeater {
                            model: [
                                qsTr("Preferences: fonts, theme, padding, cursor, notifications and more"),
                                qsTr("Make the terminal text bigger, smaller, or reset it"),
                                qsTr("Every keyboard shortcut"),
                                qsTr("The command palette: search for any action")
                            ]
                            delegate: Note {
                                required property var modelData
                                required property int index
                                Layout.row: index
                                Layout.column: 1
                                text: modelData
                                opacity: 0.8
                            }
                        }
                    }
                    Note { text: qsTr("Desktop extras (agents in the bar, a global keybinding) are optional, in Preferences → Integrations.") }

                    Heading { text: qsTr("Start working"); Layout.topMargin: 2 }
                    Body { text: qsTr("Your terminal is ready behind this window. Pick a way in:") }
                    GridLayout {
                        Layout.fillWidth: true
                        columns: 2
                        columnSpacing: 10
                        rowSpacing: 6
                        // Not while [queue] is off, or in a remote window
                        // (the queue there is opened per host).
                        readonly property bool offersQueue: config.queueEnabled && !remoteHelper.isRemote
                        KeyButton {
                            id: filesButton
                            Layout.fillWidth: true
                            Layout.minimumWidth: implicitWidth
                            text: qsTr("Open a project…")
                            onClicked: { dialog.finish(); dialog.openFiles() }
                        }
                        Note { text: qsTr("Files panel (Ctrl+Shift+E): browse to a folder and open a terminal there.") }
                        KeyButton {
                            Layout.fillWidth: true
                            Layout.minimumWidth: implicitWidth
                            text: qsTr("Recall a session…")
                            onClicked: { dialog.finish(); dialog.recallSession() }
                        }
                        Note { text: qsTr("Pick up an earlier agent conversation (Ctrl+Shift+S).") }
                        KeyButton {
                            objectName: "onboardingQueue"
                            Layout.fillWidth: true
                            Layout.minimumWidth: implicitWidth
                            visible: parent.offersQueue
                            text: qsTr("Open the Queue…")
                            onClicked: { dialog.finish(); dialog.openQueue() }
                        }
                        Note {
                            visible: parent.offersQueue
                            text: qsTr("For bigger work (Ctrl+Shift+Q): plan it with an agent. Each item is built in its own git worktree, checked, reviewed by a second model, then left for you to accept.")
                        }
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
                    Note {
                        visible: dialog.startableAgents().length > 0
                        text: qsTr("It opens the agent's own prompt and sends nothing: no request is made until you type one.")
                    }
                }
            }
        }

        // Footer: Skip / Back / the way forward.
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: appTheme.surface0
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.margins: 14
            Layout.leftMargin: 20
            Layout.rightMargin: 20
            spacing: 8
            KeyButton {
                id: skipButton
                visible: dialog.stepName === "welcome" || (dialog.stepName === "setup" && !dialog.setupDone)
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
                objectName: "onboardingNext"
                primary: true
                readonly property bool busy: dialog.stepName === "setup"
                                             && (dialog.checking || advanceTimer.running || hooksDoneTimer.running)
                enabled: !busy
                text: {
                    if (dialog.lastStep) return qsTr("Done")
                    if (dialog.step === 0) return qsTr("Get started")
                    if (dialog.setupDone) return qsTr("Next")
                    if (busy) return qsTr("Checking…")
                    if (dialog.stageName === "hooks")
                        return dialog.presentAgents().every(a => ["done", "skipped"].includes(dialog.agentState(a)))
                               ? qsTr("Continue") : qsTr("Skip the rest")
                    return qsTr("Continue")
                }
                onClicked: {
                    if (dialog.lastStep) dialog.finish()
                    else if (dialog.stepName === "setup" && !dialog.setupDone) dialog.advance()
                    else dialog.goTo(dialog.step + 1)
                }
            }
        }
    }

    // --- What each checklist item shows once it's reached ---------------------

    Component {
        id: findResult
        ColumnLayout {
            spacing: 2
            Body {
                text: dialog.presentAgents().length === 0
                      ? qsTr("No coding agents found. Cortland works as a plain terminal without one.")
                      : qsTr("Found %1.").arg(dialog.presentAgents().map(a => a.name).join(", "))
            }
            Note {
                visible: dialog.missingAgents().length > 0
                text: qsTr("Not installed: %1. Install one any time and add its hooks from Preferences → Agents.")
                      .arg(dialog.missingAgents().map(a => a.name).join(", "))
            }
        }
    }

    Component {
        id: hooksBody
        ColumnLayout {
            spacing: 8
            Body {
                visible: dialog.presentAgents().length > 0
                text: qsTr("Hooks let Cortland show what each agent is doing, and when it needs you. They go in the agent's own settings, and do nothing while Cortland isn't running.")
            }
            Body {
                visible: dialog.presentAgents().length === 0
                text: qsTr("Nothing to install. Install Claude Code, Codex, Pi, Antigravity or Grok whenever you like, then add its hooks from Preferences → Agents.")
            }
            Repeater {
                model: dialog.presentAgents()
                delegate: Rectangle {
                    id: agentRow
                    required property var modelData
                    readonly property string rowState: dialog.agentState(modelData)
                    readonly property var result: dialog.results[modelData.id]
                    objectName: "onboardingAgent-" + modelData.id
                    Layout.fillWidth: true
                    implicitHeight: agentCol.implicitHeight + 20
                    radius: Math.min(8, appTheme.radius)
                    color: rowState === "done" ? dialog.tint(appTheme.success, 0.08) : appTheme.background
                    border.color: rowState === "done" ? dialog.tint(appTheme.success, 0.5)
                                : rowState === "ready" ? appTheme.accent : appTheme.surface0
                    Behavior on color { ColorAnimation { duration: 200 } }
                    RowLayout {
                        id: agentCol
                        x: 12
                        y: 10
                        width: parent.width - 24
                        spacing: 12
                        StatusMark {
                            Layout.alignment: Qt.AlignTop
                            mark: agentRow.rowState === "ready" ? "pending" : agentRow.rowState
                        }
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 3
                            Label {
                                Layout.fillWidth: true
                                text: agentRow.modelData.name
                                font.weight: Font.Medium
                                font.pixelSize: 14
                                elide: Text.ElideRight
                            }
                            Note {
                                objectName: "onboardingGuidance-" + agentRow.modelData.id
                                color: agentRow.rowState === "done" ? appTheme.success
                                     : agentRow.rowState === "error" ? appTheme.error : appTheme.foreground
                                opacity: agentRow.rowState === "done" || agentRow.rowState === "error" ? 1 : 0.7
                                text: agentRow.rowState === "done"
                                      ? (agentRow.result && agentRow.result.ok
                                         ? qsTr("Hooks installed. Sessions started from now on report to Cortland.")
                                         : qsTr("Hooks already installed."))
                                      : agentRow.rowState === "skipped" ? qsTr("Skipped. Install its hooks later from Preferences → Agents.")
                                      : agentRow.rowState === "error"
                                        ? (agentRow.result.error.length > 0 ? agentRow.result.error
                                                                             : qsTr("Couldn't install hooks for %1.").arg(agentRow.modelData.name))
                                      : (dialog.agentChanges[agentRow.modelData.id] || agentRow.modelData.guidance || "")
                            }
                        }
                        RowLayout {
                            Layout.alignment: Qt.AlignVCenter
                            spacing: 4
                            visible: agentRow.rowState !== "done" && agentRow.rowState !== "skipped"
                            KeyButton {
                                objectName: "onboardingSkip-" + agentRow.modelData.id
                                text: qsTr("Skip")
                                onClicked: dialog.skipAgent(agentRow.modelData.id)
                            }
                            KeyButton {
                                objectName: "onboardingInstall-" + agentRow.modelData.id
                                visible: agentRow.rowState === "ready" || agentRow.rowState === "error"
                                primary: true
                                text: agentRow.rowState === "error" ? qsTr("Retry") : qsTr("Install")
                                onClicked: dialog.connect([agentRow.modelData.id])
                            }
                        }
                    }
                }
            }
            KeyButton {
                visible: dialog.connectableIds().length > 1
                text: qsTr("Install all %1").arg(dialog.connectableIds().length)
                onClicked: dialog.connect(dialog.connectableIds())
            }
            Note {
                visible: dialog.presentAgents().length > 0
                text: qsTr("Install also copies Cortland's helper commands into ~/.local/bin. Your existing settings are kept; only Cortland's entries are added.")
            }
        }
    }

    Component {
        id: readyBody
        ColumnLayout {
            spacing: 2
            Body { text: qsTr("Press Next to start working.") }
            Note { text: qsTr("Next, make it look the way you want, and start working.") }
        }
    }
}
