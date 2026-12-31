import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Cortland

// Preferences, laid out like the Mac app's: a page per topic, picked from
// the list on the left. Every control writes its key into config.toml by
// editing just that line, and the change applies live, as an edit to the
// file by hand does.
Dialog {
    id: dialog
    modal: true
    padding: 0
    topPadding: 0
    // Corners match the windows (Hyprland's rounding), as in every Omarchy app.
    Material.roundedScale: appTheme.radius
    // Fixed sizes: Material's Dialog derives its natural size from its
    // contents, which take theirs from the dialog, a binding loop.
    implicitWidth: Math.min(920, parent ? parent.width - 60 : 920)
    implicitHeight: Math.min(760, parent ? parent.height - 60 : 760)
    // A dark dim over the terminal, as first-run setup has.
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.5) }

    signal editConfigFile()
    signal showOnboarding()

    // Drawn here rather than by Material, whose layered background can
    // leave the page side transparent.
    background: Rectangle {
        color: dialog.Material.dialogColor
        radius: Math.min(10, appTheme.radius)
        border.color: appTheme.surface0
    }

    // A secondary action, outlined so it reads as a button: Material's flat
    // one is bare text.
    component OutlinedButton: Button {
        id: outlined
        flat: true
        background: Rectangle {
            implicitWidth: 64
            implicitHeight: 36
            radius: Math.min(8, appTheme.radius)
            color: Qt.alpha(appTheme.foreground, outlined.down ? 0.2 : outlined.hovered ? 0.1 : 0)
            border.width: outlined.visualFocus ? 2 : 1
            border.color: outlined.visualFocus ? appTheme.accent
                                               : Qt.alpha(appTheme.foreground, outlined.enabled ? 0.4 : 0.15)
        }
    }

    property int page: 0
    // Bumped on every config.toml reload so controls reading Q_INVOKABLE
    // config.value(...) stay in sync with external edits.
    property int configRevision: 0
    Connections {
        target: config
        function onChanged() { dialog.configRevision++ }
    }
    readonly property var pages: [
        { title: qsTr("General"), icon: '<circle cx="12" cy="12" r="3"/><path d="M19.4 15a1.7 1.7 0 0 0 .3 1.8l.1.1a2 2 0 1 1-2.8 2.8l-.1-.1a1.7 1.7 0 0 0-1.8-.3 1.7 1.7 0 0 0-1 1.5V21a2 2 0 1 1-4 0v-.1a1.7 1.7 0 0 0-1.1-1.5 1.7 1.7 0 0 0-1.8.3l-.1.1a2 2 0 1 1-2.8-2.8l.1-.1a1.7 1.7 0 0 0 .3-1.8 1.7 1.7 0 0 0-1.5-1H3a2 2 0 1 1 0-4h.1a1.7 1.7 0 0 0 1.5-1.1 1.7 1.7 0 0 0-.3-1.8l-.1-.1a2 2 0 1 1 2.8-2.8l.1.1a1.7 1.7 0 0 0 1.8.3H9a1.7 1.7 0 0 0 1-1.5V3a2 2 0 1 1 4 0v.1a1.7 1.7 0 0 0 1 1.5 1.7 1.7 0 0 0 1.8-.3l.1-.1a2 2 0 1 1 2.8 2.8l-.1.1a1.7 1.7 0 0 0-.3 1.8V9a1.7 1.7 0 0 0 1.5 1H21a2 2 0 1 1 0 4h-.1a1.7 1.7 0 0 0-1.5 1z"/>' },
        { title: qsTr("Terminal"), icon: '<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M7 9l3 3-3 3M13 15h4"/>' },
        { title: qsTr("Editor"), icon: '<path d="M12 20h9"/><path d="M16.5 3.5a2.1 2.1 0 0 1 3 3L7 19l-4 1 1-4z"/>' },
        { title: qsTr("Agents"), icon: '<path d="M10 3.5c.7 4.6 2.4 6.3 7 7-4.6.7-6.3 2.4-7 7-.7-4.6-2.4-6.3-7-7 4.6-.7 6.3-2.4 7-7z"/><path d="M18.5 14.5c.3 1.9 1 2.6 2.9 2.9-1.9.3-2.6 1-2.9 2.9-.3-1.9-1-2.6-2.9-2.9 1.9-.3 2.6-1 2.9-2.9z"/>' },
        { title: qsTr("Approvals"), icon: '<path d="M12 3l8 3v6c0 4.5-3.4 8.3-8 9-4.6-.7-8-4.5-8-9V6z"/><path d="M8.5 12l2.5 2.5 4.5-5"/>' },
        { title: qsTr("Notifications"), icon: '<path d="M18 8a6 6 0 1 0-12 0c0 7-3 9-3 9h18s-3-2-3-9"/><path d="M13.7 21a2 2 0 0 1-3.4 0"/>' },
        { title: qsTr("Integrations"), icon: '<path d="M9 7V3M15 7V3M6 7h12v4a6 6 0 0 1-12 0z"/><path d="M12 17v4"/>' },
        { title: qsTr("Remote"), icon: '<circle cx="12" cy="12" r="9"/><path d="M3.6 9h16.8M3.6 15h16.8M12 3a14 14 0 0 0 0 18M12 3a14 14 0 0 1 0 18"/>' },
        { title: qsTr("About"), icon: '<circle cx="12" cy="12" r="9"/><path d="M12 11v6M12 7.5v.5"/>' }
    ]
    // The agent whose removal preview is open, and that preview
    // (AgentInstaller.removalPreview: ok, error, changes, keeps).
    property string removingAgent: ""
    property var removal: ({})
    // What the last Install or Reinstall did, by agent id: {ok, text}. Kept
    // here because the rows are rebuilt when the installer changes.
    property var installResults: ({})
    function setInstallResult(id, result) {
        const all = Object.assign({}, installResults)
        if (result) all[id] = result
        else delete all[id]
        installResults = all
    }
    function installAgent(id, again) {
        const done = agentInstaller.install(id)
        const skillError = agentInstaller.skillError
        // The time tells a second click from the first.
        const at = Qt.formatTime(new Date(), "hh:mm:ss")
        setInstallResult(id, !done
            ? { ok: false, text: again ? qsTr("Reinstall failed: %1").arg(agentInstaller.lastError)
                                       : qsTr("Install failed: %1").arg(agentInstaller.lastError) }
            : skillError.length > 0
              ? { ok: false, text: qsTr("The hooks are installed, but not every skill: %1").arg(skillError) }
              : { ok: true, text: again ? qsTr("Reinstalled at %1. Hooks and skills are up to date.").arg(at)
                                        : qsTr("Installed at %1. Hooks and skills are up to date.").arg(at) })
    }
    function previewRemoval(id) {
        removal = agentInstaller.removalPreview(id)
        removingAgent = id
    }
    function confirmRemoval(id) {
        // Read again: the files may have changed since the preview opened,
        // and remove() refuses on the same terms the preview shows.
        setInstallResult(id, null)
        if (agentInstaller.remove(id)) {
            removingAgent = ""
        } else {
            removal = agentInstaller.removalPreview(id)
        }
    }
    onClosed: { removingAgent = ""; terminalAction = ""; installResults = ({}) }
    // The default-terminal preview that is open ("default" or "restore"),
    // and what it says (Integrations.defaultTerminalPreview: ok, error,
    // changes, keeps, result, write).
    property string terminalAction: ""
    property var terminalPlan: ({})
    function terminalPreviewFor(action) {
        return action === "restore" ? integrations.restoreTerminalPreview() : integrations.defaultTerminalPreview()
    }
    function previewTerminal(action) {
        integrations.refresh()
        terminalPlan = terminalPreviewFor(action)
        terminalAction = action
    }
    function confirmTerminal() {
        // Planned again from the list as it is now, refusing on the same
        // terms the preview shows.
        const ok = terminalAction === "restore" ? integrations.restoreTerminal() : integrations.makeDefaultTerminal()
        if (ok) terminalAction = ""
        else terminalPlan = terminalPreviewFor(terminalAction)
    }
    Connections {
        target: agentInstaller
        function onChanged() {
            if (dialog.removingAgent.length > 0) dialog.removal = agentInstaller.removalPreview(dialog.removingAgent)
        }
    }

    // Pages others open directly (their places in `pages`).
    readonly property int agentsPage: 3
    readonly property int integrationsPage: 6
    readonly property int aboutPage: 8
    onAboutToShow: { integrations.refresh(); ollama.refresh(); riskCenter.refreshIgnored() }

    // About: the doctor report runs only while its page is shown, once per
    // visit (diagnostics ignores a refresh while one is running), never in
    // the background. The window passed in tells it the renderer in use.
    function refreshDiagnostics() {
        copyFeedback = ""
        diagnostics.refresh(contentItem.Window.window)
    }
    onOpened: if (page === aboutPage) refreshDiagnostics()
    onPageChanged: if (opened && page === aboutPage) refreshDiagnostics()
    // What the Copy diagnostics button last said; cleared after a while.
    property string copyFeedback: ""
    function copyDiagnostics() {
        copyFeedback = diagnostics.copy()
            ? qsTr("Copied the report above (%1 lines) to the clipboard. Nothing was sent anywhere.")
                  .arg(diagnostics.report.split("\n").length - 1)
            : qsTr("Couldn't copy: the clipboard didn't take it. Select the text above and copy it instead.")
        copyFeedbackTimer.restart()
    }
    Timer { id: copyFeedbackTimer; interval: 6000; onTriggered: dialog.copyFeedback = "" }
    // The installer line for each channel, as install.sh takes it.
    readonly property string installCommand: "curl -fsSL https://cortland.app/install.sh | sh"

    OllamaModels { id: ollama }

    // A command or snippet to copy into the person's own config.
    component Snippet: RowLayout {
        id: snippet
        property string text
        Layout.fillWidth: true
        Layout.topMargin: 4
        spacing: 8
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: snippetText.implicitHeight + 16
            radius: Math.min(4, appTheme.radius)
            color: appTheme.mantle
            border.color: appTheme.surface0
            Text {
                id: snippetText
                x: 8
                y: 8
                width: parent.width - 16
                text: snippet.text
                color: appTheme.foreground
                font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                font.pixelSize: 12
                wrapMode: Text.WrapAnywhere
            }
        }
        Button {
            text: qsTr("Copy")
            flat: true
            onClicked: { desktop.copyText(snippet.text); text = qsTr("Copied") }
        }
    }

    function num(section, key, fallback) {
        void dialog.configRevision
        const v = Number(config.value(section, key, fallback))
        return isNaN(v) ? fallback : v
    }
    function flag(section, key, fallback) {
        void dialog.configRevision
        const v = config.value(section, key, fallback)
        return typeof v === "boolean" ? v : fallback
    }
    function list(section, key) {
        void dialog.configRevision
        const v = config.value(section, key, [])
        return Array.isArray(v) ? v.join(", ") : ""
    }
    function splitList(text) {
        return text.split(",").map(s => s.trim()).filter(s => s.length > 0)
    }

    // --- building blocks ------------------------------------------------------------------

    component Heading: Label {
        Layout.fillWidth: true
        Layout.topMargin: 18
        font.pixelSize: 13
        font.weight: Font.DemiBold
    }
    component Help: Label {
        Layout.fillWidth: true
        Layout.topMargin: 2
        wrapMode: Text.WordWrap
        opacity: 0.6
        font.pixelSize: 12
    }
    component Check: CheckBox {
        id: check
        property string section
        property string key
        property bool fallback: false
        Layout.fillWidth: true
        Layout.leftMargin: -8
        Layout.topMargin: -4
        Layout.bottomMargin: -4
        checked: dialog.flag(section, key, fallback)
        onToggled: config.setBool(section, key, checked)
        Connections {
            target: dialog
            function onConfigRevisionChanged() {
                check.checked = dialog.flag(check.section, check.key, check.fallback)
            }
        }
    }
    // A slider with its value beside it. Writes once the value stops
    // changing, so dragging doesn't rewrite the file at every step.
    component SliderRow: RowLayout {
        id: sr
        property string section
        property string key
        property real fallback
        property real from
        property real to
        property real stepSize: 1
        property string suffix: ""
        property int decimals: 0
        property real value: dialog.num(section, key, fallback)
        property bool percent: false
        Layout.fillWidth: true
        spacing: 12
        Slider {
            id: slider
            Layout.fillWidth: true
            from: sr.from
            to: sr.to
            stepSize: sr.stepSize
            snapMode: Slider.SnapAlways
            value: sr.value
            onMoved: save.restart()
        }
        Label {
            Layout.preferredWidth: 56
            horizontalAlignment: Text.AlignRight
            text: sr.percent ? Math.round(slider.value * 100) + "%" : slider.value.toFixed(sr.decimals) + sr.suffix
            font.features: { "tnum": 1 }
        }
        Timer {
            id: save
            interval: 250
            onTriggered: config.setNumber(sr.section, sr.key, Number(slider.value.toFixed(Math.max(2, sr.decimals))))
        }
        Connections {
            target: dialog
            function onConfigRevisionChanged() {
                if (!slider.pressed && !save.running) slider.value = dialog.num(sr.section, sr.key, sr.fallback)
            }
        }
    }
    component Choice: ComboBox {
        id: choice
        property string section
        property string key
        property string fallback
        // [{ value, text }]
        property var options: []
        // For a key the file may spell in more than one way.
        property var normalize: v => v
        Layout.preferredWidth: 300
        implicitHeight: 38
        topInset: 0
        bottomInset: 0
        textRole: "text"
        valueRole: "value"
        model: options
        function indexForConfig() {
            void dialog.configRevision
            const v = normalize(String(config.value(section, key, fallback)))
            const i = options.findIndex(o => o.value === v)
            return i >= 0 ? i : options.findIndex(o => o.value === fallback)
        }
        currentIndex: indexForConfig()
        onActivated: config.setString(section, key, currentValue)
        Connections {
            target: dialog
            function onConfigRevisionChanged() { choice.currentIndex = choice.indexForConfig() }
        }
    }
    // An Ollama model from the installed ones, or "" for the automatic pick.
    // A configured model that isn't installed stays listed, marked, so the
    // box never shows a value the file doesn't hold.
    component ModelChoice: Choice {
        property string automaticText
        options: {
            void dialog.configRevision
            const current = String(config.value(section, key, ""))
            const list = [{ value: "", text: automaticText }]
            for (const m of ollama.models) list.push({ value: m, text: m })
            if (current !== "" && !ollama.models.includes(current))
                list.push({ value: current, text: qsTr("%1 (not installed)").arg(current) })
            return list
        }
        fallback: ""
    }
    component NumberField: ThemedTextField {
        id: nf
        property string section
        property string key
        property int fallback
        property int minimum: 0
        Layout.preferredWidth: 100
        horizontalAlignment: TextInput.AlignRight
        validator: IntValidator { bottom: nf.minimum }
        text: String(dialog.num(section, key, fallback))
        onEditingFinished: if (acceptableInput) config.setNumber(section, key, Number(text))
        Connections {
            target: dialog
            function onConfigRevisionChanged() {
                if (!nf.activeFocus) nf.text = String(dialog.num(nf.section, nf.key, nf.fallback))
            }
        }
    }
    component GlobField: ThemedTextField {
        id: gf
        property string section
        property string key
        Layout.fillWidth: true
        text: dialog.list(section, key)
        onEditingFinished: config.setStringList(section, key, dialog.splitList(text))
        Connections {
            target: dialog
            function onConfigRevisionChanged() {
                if (!gf.activeFocus) gf.text = dialog.list(gf.section, gf.key)
            }
        }
    }

    // --- layout: the page list, then the page ----------------------------------------------

    contentItem: RowLayout {
        spacing: 0

        Rectangle {
            Layout.preferredWidth: 190
            Layout.fillHeight: true
            color: appTheme.mantle
            radius: Math.min(8, appTheme.radius)
            // Square on the right, where it meets the page.
            Rectangle { anchors.right: parent.right; width: parent.radius; height: parent.height; color: parent.color }

            Column {
                anchors.fill: parent
                anchors.topMargin: 18
                spacing: 2
                Label {
                    x: 20
                    text: qsTr("Preferences")
                    font.pixelSize: 16
                    font.weight: Font.DemiBold
                    bottomPadding: 12
                }
                Repeater {
                    model: dialog.pages
                    delegate: Rectangle {
                        id: navItem
                        required property var modelData
                        required property int index
                        readonly property bool current: dialog.page === index
                        x: 8
                        width: parent.width - 16
                        height: 34
                        radius: Math.min(6, appTheme.radius)
                        color: current ? appTheme.surface0 : navHover.hovered ? Qt.lighter(appTheme.mantle, 1.3) : "transparent"
                        VectorIcon {
                            x: 12
                            anchors.verticalCenter: parent.verticalCenter
                            width: 18
                            height: 18
                            svg: navItem.modelData.icon
                            color: navItem.current ? appTheme.accent : appTheme.overlay0
                        }
                        Label {
                            x: 42
                            anchors.verticalCenter: parent.verticalCenter
                            text: navItem.modelData.title
                            color: navItem.current ? appTheme.foreground : appTheme.subtext0
                        }
                        HoverHandler { id: navHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler { onTapped: navItem.choose() }
                        // Keyboard: Tab reaches the list, Up/Down move through
                        // it and open each page, Enter or Space opens the one
                        // focused.
                        objectName: "prefsNav-" + index
                        activeFocusOnTab: true
                        Accessible.role: Accessible.PageTab
                        Accessible.name: modelData.title
                        Accessible.onPressAction: choose()
                        border.width: activeFocus ? 1 : 0
                        border.color: appTheme.accent
                        function choose() { dialog.page = navItem.index; pageScroll.contentItem.contentY = 0 }
                        function step(by) {
                            const next = (navItem.index + by + dialog.pages.length) % dialog.pages.length
                            dialog.page = next
                            pageScroll.contentItem.contentY = 0
                            for (let i = 0; i < parent.children.length; ++i) {
                                const c = parent.children[i]
                                if (c.objectName === "prefsNav-" + next) { c.forceActiveFocus(Qt.TabFocusReason); break }
                            }
                        }
                        Keys.onUpPressed: step(-1)
                        Keys.onDownPressed: step(1)
                        Keys.onReturnPressed: choose()
                        Keys.onEnterPressed: choose()
                        Keys.onSpacePressed: choose()
                    }
                }
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            ScrollView {
                id: pageScroll
                Layout.fillWidth: true
                Layout.fillHeight: true
                contentWidth: availableWidth
                clip: true

                StackLayout {
                    x: 28
                    width: pageScroll.availableWidth - 56
                    currentIndex: dialog.page
                    // The page's own height, not the tallest page's.
                    height: children[currentIndex] ? children[currentIndex].implicitHeight + 28 : 0

                    // --- General ---------------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        Heading { text: qsTr("Interface size") }
                        SliderRow {
                            section: "window"; key: "ui_scale"; fallback: 1.0
                            from: 0.75; to: 2.0; stepSize: 0.05; percent: true
                        }
                        Help { text: qsTr("The rail, sidebar, tabs, dialogs, and changes pane. The terminal's text keeps the size set under Terminal.") }

                        Heading { text: qsTr("Sidebar text size") }
                        SliderRow {
                            section: "sidebar"; key: "font_size"; fallback: 13
                            from: 10; to: 24; suffix: " pt"
                        }
                        Help { text: qsTr("The text in the Files, Search, Agents, and Changes panels, on top of the interface size. Rows grow to fit.") }

                        Heading { text: qsTr("Window opacity") }
                        SliderRow {
                            section: "window"; key: "opacity"; fallback: 1.0
                            from: 0.3; to: 1.0; stepSize: 0.05; percent: true
                        }
                        Help { text: qsTr("Omarchy's Hyprland rules already make windows translucent, so 100% avoids applying it twice.") }

                        Heading { text: qsTr("Behavior") }
                        Check {
                            section: "behavior"; key: "restore_session"; fallback: false
                            text: qsTr("Reopen all previous tabs on launch, idle shells too (sessions kept running come back either way)")
                        }
                        Check {
                            section: "behavior"; key: "confirm_close"; fallback: true
                            text: qsTr("Confirm before quitting or closing tabs and panes that are running something")
                        }
                        Check {
                            section: "window"; key: "agent_avatars"; fallback: false
                            text: qsTr("Show agent avatars in pane headers")
                        }
                        Help { text: qsTr("A small character at the start of each pane header that shows its agent working, needing you, done, or failed. When a pane needs you, finishes, or fails, it pops out over the pane for a moment; click it to replay. It moves only while the window is active.") }

                        Heading { text: qsTr("Config file") }
                        Help { text: config.path }
                        Button {
                            text: qsTr("Edit config.toml…")
                            onClicked: { dialog.close(); dialog.editConfigFile() }
                        }

                        Heading { text: qsTr("First-run setup") }
                        Help { text: qsTr("Connect agents, see the desktop options that apply here, and ways to start. Nothing changes until you choose it.") }
                        Button {
                            text: qsTr("Show first-run setup…")
                            enabled: !remoteHelper.isRemote
                            onClicked: dialog.showOnboarding()
                        }
                    }

                    // --- Terminal -------------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        Heading { text: qsTr("Font family") }
                        ComboBox {
                            id: familyBox
                            Layout.preferredWidth: 300
                            implicitHeight: 38
                            topInset: 0
                            bottomInset: 0
                            readonly property var families: [qsTr("System monospace")].concat(desktop.monospaceFamilies())
                            model: families
                            currentIndex: config.fontFamily.length === 0 ? 0 : Math.max(0, families.indexOf(config.fontFamily))
                            onActivated: (i) => config.setString("font", "family", i === 0 ? "" : families[i])
                        }
                        Heading { text: qsTr("Font size") }
                        SliderRow {
                            section: "font"; key: "size"; fallback: 13
                            from: 8; to: 24; suffix: " pt"
                        }
                        Check {
                            Layout.topMargin: 4
                            section: "font"; key: "bold_is_bright"; fallback: false
                            text: qsTr("Use bright colors for bold text")
                        }

                        Heading { text: qsTr("Content padding") }
                        SliderRow {
                            section: "window"; key: "padding"; fallback: 14
                            from: 0; to: 32; suffix: " px"
                        }

                        Heading { text: qsTr("Cursor") }
                        Choice {
                            section: "cursor"; key: "shape"; fallback: "block"
                            options: [{ value: "block", text: qsTr("Block") }, { value: "ibeam", text: qsTr("Bar") },
                                      { value: "underline", text: qsTr("Underline") }]
                        }
                        Check { section: "cursor"; key: "blink"; fallback: true; text: qsTr("Blink") }

                        Heading { text: qsTr("Scrollback") }
                        RowLayout {
                            NumberField { section: "behavior"; key: "scrollback_lines"; fallback: 10000; minimum: -1 }
                            Label { text: qsTr("lines (-1 for unlimited)"); opacity: 0.6 }
                        }

                        Heading { text: qsTr("Scrolling, pointer, and bell") }
                        Check {
                            section: "behavior"; key: "scroll_on_keystroke"; fallback: true
                            text: qsTr("Jump to the bottom when typing")
                        }
                        Check {
                            section: "behavior"; key: "scroll_on_output"; fallback: false
                            text: qsTr("Jump to the bottom when new output arrives")
                        }
                        Check {
                            section: "behavior"; key: "mouse_autohide"; fallback: true
                            text: qsTr("Hide the pointer while typing")
                        }
                        Check {
                            section: "behavior"; key: "audible_bell"; fallback: false
                            text: qsTr("Play a sound on the terminal bell")
                        }

                        Heading { text: qsTr("Links and clipboard") }
                        Check {
                            section: "behavior"; key: "allow_hyperlinks"; fallback: true
                            text: qsTr("Open links with Ctrl+click")
                        }
                        Check {
                            section: "behavior"; key: "clipboard_write"; fallback: true
                            text: qsTr("Let programs copy to the clipboard (OSC 52)")
                        }

                        Heading { text: qsTr("Shell integration") }
                        Check {
                            section: "shell"; key: "integration"; fallback: true
                            text: qsTr("Load Cortland's shell integration into bash and zsh")
                        }
                        Help { text: qsTr("Reports each command, its exit status, and the directory, for failed-command marks, notifications, and the Files and Changes panels. Applies to new panes.") }
                    }

                    // --- Editor ---------------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        Heading { text: qsTr("Files open in") }
                        Choice {
                            section: "editor"; key: "file_open_mode"; fallback: "terminal"
                            options: [{ value: "terminal", text: qsTr("Terminal editor ($EDITOR)") },
                                      { value: "builtin", text: qsTr("Built-in editor") }]
                        }
                        Help { text: config.editorBuiltin
                            ? qsTr("Files from the Files, Search, and Changes panels, quick open, and Ctrl+click open in Cortland's editor, in a split beside the current pane.")
                            : qsTr("Files open in $EDITOR (nvim when unset) in a new tab.") }

                        Heading { text: qsTr("Font family") }
                        ComboBox {
                            Layout.preferredWidth: 300
                            implicitHeight: 38
                            topInset: 0
                            bottomInset: 0
                            readonly property var families: [qsTr("Same as the terminal")].concat(desktop.monospaceFamilies())
                            model: families
                            currentIndex: config.editorFontFamily.length === 0 ? 0 : Math.max(0, families.indexOf(config.editorFontFamily))
                            onActivated: (i) => config.setString("editor", "font_family", i === 0 ? "" : families[i])
                        }
                        Heading { text: qsTr("Text size") }
                        SliderRow {
                            section: "editor"; key: "font_size"; fallback: 13
                            from: 8; to: 32; suffix: " pt"
                        }
                        Check {
                            Layout.topMargin: 4
                            section: "editor"; key: "word_wrap"; fallback: true
                            text: qsTr("Wrap long lines")
                        }
                        Check {
                            section: "editor"; key: "live_reload"; fallback: true
                            text: qsTr("Reload open files when they change on disk")
                        }
                        Help { text: qsTr("A file with unsaved edits is never replaced without asking: Reload, or Keep Mine.") }
                        Check {
                            section: "editor"; key: "markdown_read_mode"; fallback: false
                            text: qsTr("Open Markdown files in read mode (Ctrl+Shift+M switches)")
                        }

                        Heading { text: qsTr("Diff font size") }
                        SliderRow {
                            section: "diff"; key: "font_size"; fallback: config.diffFontSize
                            from: 8; to: 32; suffix: " pt"
                        }
                        Help { text: qsTr("The changes pane's diff text.") }

                        Heading { text: qsTr("Diff context") }
                        RowLayout {
                            NumberField { section: "diff"; key: "context_lines"; fallback: 3 }
                            Label { text: qsTr("unchanged lines around each change"); opacity: 0.6 }
                        }

                        Heading { text: qsTr("Files panel") }
                        Check {
                            section: "editor"; key: "show_hidden_files"; fallback: false
                            text: qsTr("Show hidden and gitignored files, dimmed (Ctrl+Shift+.)")
                        }
                    }

                    // --- Agents ---------------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        Heading { text: qsTr("Agent integrations") }
                        Help { text: qsTr("Installing adds Cortland's hooks to the agent's own settings, so its state, context usage, and cost show up live, and Claude Code's and agy's file edits can go through Cortland. The hooks stay silent when Cortland isn't running. Safe to run more than once. Remove takes out only what Cortland added, and shows what it will change first.") }
                        Repeater {
                            model: agentInstaller.agents
                            delegate: ColumnLayout {
                                id: agentRow
                                required property var modelData
                                readonly property bool previewing: dialog.removingAgent === modelData.id
                                Layout.fillWidth: true
                                Layout.topMargin: 6
                                spacing: 6
                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 12
                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        spacing: 2
                                        Label { text: modelData.name; font.weight: Font.Medium }
                                        // Three facts, kept apart: the command on
                                        // PATH, the settings folder, the hooks.
                                        Label {
                                            objectName: "agentFacts-" + modelData.id
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            opacity: 0.6
                                            font.pixelSize: 12
                                            text: [
                                                modelData.onPath ? qsTr("%1 on PATH").arg(modelData.command)
                                                                 : qsTr("No %1 on PATH").arg(modelData.command),
                                                modelData.detected ? qsTr("%1 found").arg(modelData.configDir)
                                                : modelData.onPath ? qsTr("%1 not created yet (made on first run)").arg(modelData.configDir)
                                                                   : qsTr("No %1").arg(modelData.configDir),
                                                modelData.installed ? qsTr("Hooks installed") : qsTr("No hooks")
                                            ].concat(!modelData.installed ? []
                                                     : [modelData.skills ? qsTr("Skills installed") : qsTr("Skills missing")])
                                             .join("  ·  ")
                                        }
                                        Label {
                                            objectName: "agentGuidance-" + modelData.id
                                            visible: modelData.status !== "connected" && text.length > 0
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            opacity: 0.8
                                            font.pixelSize: 12
                                            color: modelData.status === "stale" ? appTheme.warning : appTheme.foreground
                                            text: modelData.guidance || ""
                                        }
                                        Label {
                                            objectName: "agentInstallResult-" + modelData.id
                                            readonly property var result: dialog.installResults[modelData.id]
                                            visible: result !== undefined
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            font.pixelSize: 12
                                            color: result && !result.ok ? appTheme.error : appTheme.success
                                            text: result ? result.text : ""
                                        }
                                    }
                                    Button {
                                        objectName: "agentInstall-" + modelData.id
                                        Layout.alignment: Qt.AlignTop
                                        visible: !modelData.installed
                                        text: qsTr("Install")
                                        // On PATH is enough: an agent that has never run gets its
                                        // settings file created, as first-run setup does.
                                        enabled: modelData.detected || modelData.onPath
                                        onClicked: dialog.installAgent(modelData.id, false)
                                    }
                                    OutlinedButton {
                                        objectName: "agentReinstall-" + modelData.id
                                        Layout.alignment: Qt.AlignTop
                                        visible: modelData.installed
                                        text: qsTr("Reinstall")
                                        enabled: modelData.detected || modelData.onPath || modelData.installed
                                        onClicked: dialog.installAgent(modelData.id, true)
                                    }
                                    // Opens a preview below; nothing changes
                                    // until its own Remove is pressed.
                                    OutlinedButton {
                                        objectName: "agentRemove-" + modelData.id
                                        Layout.alignment: Qt.AlignTop
                                        visible: modelData.removable
                                        text: qsTr("Remove…")
                                        enabled: !agentRow.previewing
                                        onClicked: dialog.previewRemoval(modelData.id)
                                    }
                                }
                                // What Remove will change and keep, read from
                                // the files as they are now.
                                Rectangle {
                                    objectName: "agentRemovalPreview-" + modelData.id
                                    visible: agentRow.previewing
                                    Layout.fillWidth: true
                                    implicitHeight: previewColumn.implicitHeight + 16
                                    radius: Math.min(8, appTheme.radius)
                                    color: "transparent"
                                    border.color: dialog.removal.ok ? appTheme.surface0 : appTheme.warning
                                    ColumnLayout {
                                        id: previewColumn
                                        anchors.fill: parent
                                        anchors.margins: 12
                                        spacing: 4
                                        Label {
                                            objectName: "agentRemovalTitle-" + modelData.id
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            font.weight: Font.Medium
                                            text: !dialog.removal.ok
                                                  ? qsTr("Can't remove %1's integration safely").arg(modelData.name)
                                                  : (dialog.removal.changes || []).length > 0
                                                    ? qsTr("Removing %1's integration will:").arg(modelData.name)
                                                    : qsTr("Nothing of Cortland's is left for %1.").arg(modelData.name)
                                        }
                                        Label {
                                            objectName: "agentRemovalError-" + modelData.id
                                            visible: !dialog.removal.ok
                                            Layout.fillWidth: true
                                            wrapMode: Text.WordWrap
                                            font.pixelSize: 12
                                            color: appTheme.warning
                                            text: dialog.removal.error || ""
                                        }
                                        Repeater {
                                            model: agentRow.previewing ? (dialog.removal.changes || []) : []
                                            delegate: Label {
                                                required property string modelData
                                                Layout.fillWidth: true
                                                wrapMode: Text.WordWrap
                                                font.pixelSize: 12
                                                text: "–  " + modelData
                                            }
                                        }
                                        Label {
                                            visible: (dialog.removal.keeps || []).length > 0
                                            Layout.topMargin: 4
                                            font.pixelSize: 12
                                            opacity: 0.6
                                            text: qsTr("It keeps:")
                                        }
                                        Repeater {
                                            model: agentRow.previewing ? (dialog.removal.keeps || []) : []
                                            delegate: Label {
                                                required property string modelData
                                                Layout.fillWidth: true
                                                wrapMode: Text.WordWrap
                                                font.pixelSize: 12
                                                opacity: 0.6
                                                text: "–  " + modelData
                                            }
                                        }
                                        RowLayout {
                                            Layout.topMargin: 4
                                            Layout.alignment: Qt.AlignRight
                                            spacing: 8
                                            Button {
                                                objectName: "agentRemovalCancel-" + modelData.id
                                                flat: true
                                                text: qsTr("Cancel")
                                                onClicked: dialog.removingAgent = ""
                                            }
                                            Button {
                                                objectName: "agentRemovalConfirm-" + modelData.id
                                                visible: dialog.removal.ok === true && (dialog.removal.changes || []).length > 0
                                                text: qsTr("Remove")
                                                flat: true
                                                highlighted: true
                                                Material.accent: appTheme.error
                                                onClicked: dialog.confirmRemoval(modelData.id)
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        Label {
                            // An install's error shows in its own row.
                            visible: agentInstaller.lastError.length > 0
                                     && !Object.values(dialog.installResults).some(r => r.text.endsWith(agentInstaller.lastError))
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: appTheme.error
                            text: agentInstaller.lastError
                        }

                        Heading { text: qsTr("Optional skills") }
                        Check {
                            section: "skills"; key: "delegate"; fallback: true
                            text: qsTr("Delegate skill: hand a task to a worker agent and review it")
                        }
                        Help { text: qsTr("Installs the delegate skill beside cortland-panes for each integrated agent. Only runs when you ask; each delegation starts a second agent session and uses tokens. Unchecking removes the copies Cortland installed.") }
                        Help {
                            visible: agentInstaller.userDelegateAgents.length > 0
                            text: qsTr("Your own copy is installed (%1); Cortland leaves it alone.").arg(agentInstaller.userDelegateAgents.join(", "))
                        }
                        Check {
                            section: "skills"; key: "second-opinion"; fallback: true
                            text: qsTr("Second-opinion skill: have another agent review a conclusion")
                        }
                        Help { text: qsTr("Installs the second-opinion skill beside cortland-panes for each integrated agent. Only runs when you ask; each review starts a second agent session and uses tokens. Unchecking removes the copies Cortland installed.") }
                        Help {
                            visible: agentInstaller.userSecondOpinionAgents.length > 0
                            text: qsTr("Your own copy is installed (%1); Cortland leaves it alone.").arg(agentInstaller.userSecondOpinionAgents.join(", "))
                        }

                        Heading { text: qsTr("Work queue") }
                        Check {
                            id: queueEnabled
                            objectName: "queueEnabledCheck"
                            section: "queue"; key: "enabled"; fallback: true
                            text: qsTr("Run queued specs as agent tasks, checked and reviewed by another model")
                            // Wrapped, not elided, in a narrow window.
                            Component.onCompleted: {
                                contentItem.wrapMode = Text.WordWrap
                                contentItem.elide = Text.ElideNone
                            }
                        }
                        Help { text: qsTr("Queue items live in .cortland/queue/ in each repository. Nothing is merged or pushed automatically. Uncheck to hide the queue panel.") }
                        ColumnLayout {
                            Layout.fillWidth: true
                            Layout.topMargin: 8
                            spacing: 6
                            enabled: queueEnabled.checked
                            opacity: enabled ? 1 : 0.5
                            Label { text: qsTr("Items worked on at once, per repository") }
                            SliderRow {
                                objectName: "queueMaxRunningRow"
                                section: "queue"; key: "max_running"; fallback: 2
                                from: 1; to: 16
                            }
                            Label { Layout.topMargin: 4; text: qsTr("After the reviewer's verdict") }
                            Choice {
                                objectName: "queueReviewChoice"
                                Layout.preferredWidth: 360
                                section: "queue"; key: "review"; fallback: "suggest"
                                // The spellings the queue accepts.
                                normalize: v => v.trim().toLowerCase().replace(/-/g, "_")
                                options: [{ value: "suggest", text: qsTr("Show it to me; I decide") },
                                          { value: "send_back", text: qsTr("Send work back; I accept") },
                                          { value: "accept", text: qsTr("Send work back and accept it") },
                                          { value: "off", text: qsTr("Off: no reviewer") }]
                            }
                            Help { text: qsTr("An item's own review: setting wins. An accepted item still isn't merged. The worker, reviewer, timeouts and more are [queue] keys in config.toml.") }
                        }

                        Heading { text: qsTr("When an agent finishes a turn that changed files") }
                        Choice {
                            Layout.preferredWidth: 360
                            section: "changes"; key: "show_on_agent_done"; fallback: "split"
                            options: [{ value: "split", text: qsTr("Show the changes beside the agent") },
                                      { value: "tab", text: qsTr("Show the changes in a new tab") },
                                      { value: "off", text: qsTr("Don't show the changes") }]
                        }
                        Help { text: qsTr("The changes pane never takes keyboard focus. Needs an agent with Cortland's hooks installed (above). A changes pane already open for the same checkout is reused.") }

                        Heading { text: qsTr("Risky changes") }
                        Check {
                            section: "alarm"; key: "enabled"; fallback: true
                            text: qsTr("Warn about risky changes an agent makes")
                        }
                        Help { text: qsTr("After each turn, Cortland looks through what changed for leaked keys, edited git hooks and CI files, new install scripts and weakened tests, and says so on the agent's row in the Agents panel. Fixed rules on this computer, no AI. It only warns.") }
                        Label {
                            Layout.topMargin: 8
                            visible: riskCenter.ignored.length > 0 || riskCenter.ignoredError.length > 0
                            text: qsTr("Ignored warnings")
                        }
                        Label {
                            Layout.fillWidth: true
                            visible: riskCenter.ignoredError.length > 0
                            text: riskCenter.ignoredError
                            textFormat: Text.PlainText
                            color: appTheme.error
                            font.pixelSize: 12
                            wrapMode: Text.Wrap
                        }
                        Repeater {
                            model: riskCenter.ignored
                            delegate: RowLayout {
                                id: ignoredRow
                                required property var modelData
                                Layout.fillWidth: true
                                spacing: 8
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 0
                                    Label {
                                        Layout.fillWidth: true
                                        text: ignoredRow.modelData.label
                                        textFormat: Text.PlainText
                                        wrapMode: Text.Wrap
                                    }
                                    Label {
                                        Layout.fillWidth: true
                                        text: ignoredRow.modelData.project + " · " + ignoredRow.modelData.date
                                        textFormat: Text.PlainText
                                        opacity: 0.6
                                        font.pixelSize: 12
                                        elide: Text.ElideRight
                                        HoverHandler { id: projectHover }
                                        ToolTip.visible: projectHover.hovered
                                        ToolTip.delay: 600
                                        ToolTip.text: ignoredRow.modelData.repository
                                    }
                                }
                                Button {
                                    flat: true
                                    text: qsTr("Remove")
                                    Accessible.name: qsTr("Stop ignoring: %1").arg(ignoredRow.modelData.label)
                                    onClicked: riskCenter.removeIgnored(ignoredRow.modelData.repository, ignoredRow.modelData.id)
                                }
                            }
                        }

                        Heading { text: qsTr("Session titles") }
                        Check {
                            id: titlesEnabled
                            section: "session_titles"; key: "enabled"; fallback: true
                            text: qsTr("Title agent sessions in a few words")
                        }
                        Help { text: qsTr("The Agents panel names each session from the agent's own title, or with the local Ollama when the agent has none. Titles are never made by a cloud model.") }
                        ModelChoice {
                            visible: ollama.available
                            enabled: titlesEnabled.checked
                            Layout.topMargin: 6
                            Layout.preferredWidth: 360
                            section: "session_titles"; key: "ollama_model"
                            automaticText: qsTr("Ollama: gemma4:12b if installed")
                        }
                        Help {
                            visible: !ollama.available
                            text: qsTr("Install Ollama to make session titles on this computer.")
                        }
                    }

                    // --- Approvals -------------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        Heading { text: qsTr("Agent permissions") }
                        Help { text: qsTr("How much agents may do without asking. Applies to the next agent started, including in an open pane; running sessions keep their permissions.") }
                        Help { text: qsTr("Pi has no approval prompts of its own. Its file edits still come to Cortland under these modes, but its shell commands always run without asking.") }
                        ButtonGroup { id: modeGroup }
                        Repeater {
                            model: [
                                { mode: "ask", title: qsTr("Ask before changes"),
                                  detail: qsTr("Claude Code edits come to Cortland for review; Codex runs read-only and asks before going further.") },
                                { mode: "auto", title: qsTr("Auto-approve edits inside the workspace"),
                                  detail: qsTr("Edits inside the project directory apply without asking. Anything outside it still asks.") },
                                { mode: "review", title: qsTr("Auto inside the workspace, safety-reviewed"),
                                  detail: qsTr("The same, with other requests that cross the workspace boundary going to the agent's own reviewer instead of you.") },
                                { mode: "bypass", title: qsTr("Full access (no prompts, no sandbox)"),
                                  detail: qsTr("No boundary and no prompts anywhere.") }
                            ]
                            delegate: RadioButton {
                                id: radio
                                required property var modelData
                                Layout.fillWidth: true
                                Layout.leftMargin: -8
                                ButtonGroup.group: modeGroup
                                // A remote window shows the mode its host enforces, which
                                // another attached window may have chosen.
                                checked: (remoteHelper.isRemote && daemonControl.hostApprovalMode.length > 0
                                          ? daemonControl.hostApprovalMode : config.approvalMode) === modelData.mode
                                onClicked: {
                                    config.setString("approval", "mode", modelData.mode)
                                    if (remoteHelper.isRemote) daemonControl.requestApprovalMode(modelData.mode)
                                }
                                // With text set, Material puts the circle at the left instead
                                // of centering it over the labels; it then lines up with the title.
                                text: modelData.title
                                Binding { target: radio.indicator; property: "y"; value: radio.topPadding + (titleLabel.height - radio.indicator.height) / 2 }
                                contentItem: Column {
                                    leftPadding: 32
                                    spacing: 2
                                    Label { id: titleLabel; text: radio.modelData.title }
                                    Label {
                                        width: radio.availableWidth - 32
                                        text: radio.modelData.detail
                                        opacity: 0.6
                                        font.pixelSize: 12
                                        wrapMode: Text.WordWrap
                                    }
                                }
                            }
                        }

                        // Not a Check: this one is never saved to config.toml.
                        CheckBox {
                            Layout.fillWidth: true
                            Layout.leftMargin: -8
                            Layout.topMargin: 4
                            text: qsTr("Auto-approve edits inside the workspace for this session only")
                            checked: approvals.sessionAutoApprove
                            enabled: config.approvalMode === "ask"
                            onToggled: approvals.sessionAutoApprove = checked
                        }
                        Help { text: qsTr("Raises Ask to Auto until you turn it off or quit, without changing config.toml. Also in the command palette.") }

                        Heading { text: qsTr("Always allow (comma-separated globs)") }
                        GlobField { section: "approval"; key: "auto_allow"; placeholderText: "src/**, docs/**" }
                        Help { text: qsTr("Claude and Pi edits to these paths apply without asking. Codex doesn't show its auto-applied edits to Cortland.") }

                        Heading { text: qsTr("Always ask (comma-separated globs)") }
                        GlobField { section: "approval"; key: "always_ask"; placeholderText: ".env, **/secrets/**, *.pem" }
                        Help { text: qsTr("Highest precedence for Claude and Pi, but it can't override Codex's own sandbox or reviewer.") }

                        Check {
                            Layout.topMargin: 12
                            section: "approval"; key: "worktree_auto_approve"; fallback: false
                            text: qsTr("Auto-approve edits inside registered worktrees")
                        }
                        Help { text: qsTr("Claude and Pi edits inside the pane's registered worktree apply automatically. Codex's workspace already follows the directory it starts in.") }

                        Heading { Layout.topMargin: 12; text: qsTr("Sandbox (Linux)") }
                        Help {
                            visible: automation.sandboxAvailable
                            text: qsTr("bwrap is installed. A sandboxed pane sees the system read-only, its repository or worktree read-write, and an empty home with only shell startup files and agent state: never ~/.ssh, ~/.aws, ~/.gnupg, or the rest of your home. Open one from the command palette (New Sandboxed Pane, New Sandboxed Tab) or a worktree's menu in the Changes panel.")
                        }
                        Help {
                            visible: !automation.sandboxAvailable
                            opacity: 1
                            color: appTheme.error
                            text: qsTr("Sandboxing needs bubblewrap, which isn't installed. Install the bubblewrap package (it provides bwrap) to use sandboxed panes.")
                        }
                        Check {
                            enabled: automation.sandboxAvailable
                            section: "sandbox"; key: "auto_approve"; fallback: true
                            text: qsTr("Auto-approve edits in sandboxed panes")
                        }
                        Help { text: qsTr("Agent edits inside a sandboxed pane's workspace apply without asking, and agents started there begin in Auto. Always ask still asks.") }
                        Check {
                            enabled: automation.sandboxAvailable
                            section: "sandbox"; key: "allow_network"; fallback: true
                            text: qsTr("Allow network in sandboxed panes")
                        }
                        Help { text: qsTr("Agents need the network to reach their model. Turn off to open new sandboxed panes offline, or limit them to the hosts you list with allow_hosts under [sandbox] in config.toml.") }
                        Check {
                            enabled: automation.sandboxAvailable
                            section: "sandbox"; key: "enabled"; fallback: false
                            text: qsTr("Sandbox new panes by default")
                        }
                        Help { text: qsTr("New tabs and splits start sandboxed. More paths can be mounted with extra_rw and extra_ro under [sandbox] in config.toml, environment variables passed in with env, and per-repository settings given with [[sandbox.profile]]. Offline panes are in the command palette and the tab menu.") }
                    }

                    // --- Notifications ---------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        Check {
                            Layout.topMargin: 14
                            id: notifyAll
                            section: "notifications"; key: "enabled"; fallback: false
                            text: qsTr("Enable desktop notifications")
                        }
                        Help { text: qsTr("Off by default. Cortland only notifies when its window isn't focused, and never steals focus. Clicking a notification opens that tab and pane.") }

                        Heading { text: qsTr("Notify me when") }
                        Check { enabled: notifyAll.checked; section: "notifications"; key: "needs_input"; text: qsTr("An agent needs input") }
                        Check { enabled: notifyAll.checked; section: "notifications"; key: "finished"; text: qsTr("An agent finished") }
                        Check { enabled: notifyAll.checked; section: "notifications"; key: "command_failed"; text: qsTr("A command failed (in a pane you weren't viewing)") }
                        Check { enabled: notifyAll.checked; section: "notifications"; key: "long_running_command"; text: qsTr("A long-running command finished") }

                        Heading { text: qsTr("Long-running threshold") }
                        RowLayout {
                            NumberField { enabled: notifyAll.checked; section: "notifications"; key: "long_running_threshold_seconds"; fallback: 30; minimum: 1 }
                            Label { text: qsTr("seconds a command must run to count"); opacity: 0.6 }
                        }
                        Heading { text: qsTr("Background grace") }
                        RowLayout {
                            NumberField { enabled: notifyAll.checked; section: "notifications"; key: "background_grace_seconds"; fallback: 0 }
                            Label { text: qsTr("seconds"); opacity: 0.6 }
                        }
                        Help { text: qsTr("How long Cortland must be in the background before finished and failed notifications fire, so a quick look away doesn't ping. \"Needs input\" ignores this.") }
                    }

                    // --- Integrations ----------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        Help {
                            Layout.topMargin: 14
                            text: qsTr("Optional pieces for your desktop, shown only where they apply. Nothing here is installed or changed until you press its button.")
                        }
                        Help {
                            visible: !integrations.omarchyShell && !integrations.waybar && !integrations.hyprland && !integrations.terminalChooser
                            text: qsTr("No Omarchy bar, Waybar, Hyprland, or xdg-terminal-exec was found on this machine.")
                        }

                        Heading { visible: integrations.omarchyShell; text: qsTr("Omarchy bar") }
                        Help {
                            visible: integrations.omarchyShell
                            text: qsTr("A widget showing how many agents need you and how many are working, with each one in its tooltip. Click it to jump to the next agent needing you. It hides while Cortland isn't running.")
                        }
                        RowLayout {
                            visible: integrations.omarchyShell
                            Layout.fillWidth: true
                            Label {
                                Layout.fillWidth: true
                                text: integrations.barWidgetInstalled ? qsTr("In your bar, on the right.") : qsTr("Not installed.")
                                opacity: 0.8
                            }
                            Button {
                                text: integrations.barWidgetInstalled ? qsTr("Remove") : qsTr("Add to Bar")
                                flat: integrations.barWidgetInstalled
                                enabled: !integrations.barWidgetBusy
                                onClicked: integrations.barWidgetInstalled ? integrations.removeBarWidget() : integrations.installBarWidget()
                            }
                        }

                        Heading { visible: integrations.waybar; text: qsTr("Waybar") }
                        Help {
                            visible: integrations.waybar
                            text: qsTr("Add this module to your Waybar config, and \"custom/cortland\" to one of its modules lists. It shows the same counts and hides while nothing is running.")
                        }
                        Snippet { visible: integrations.waybar; text: integrations.waybarModule() }

                        Heading { visible: integrations.hyprland; text: qsTr("Keyboard shortcut") }
                        Help {
                            visible: integrations.hyprland
                            text: qsTr("Jump to the agent needing you from any workspace, the way Ctrl+Shift+J does inside Cortland. Add this line to %1; Super+Shift+J is free in Omarchy's defaults.")
                                  .arg(integrations.keybinding().startsWith("o.bind") ? "~/.config/hypr/bindings.lua" : "~/.config/hypr/hyprland.conf")
                        }
                        Snippet { visible: integrations.hyprland; text: integrations.keybinding() }

                        Heading { visible: integrations.terminalChooser; text: qsTr("Default terminal") }
                        Help {
                            objectName: "terminalStatus"
                            visible: integrations.terminalChooser
                            text: (integrations.isDefaultTerminal
                                ? (integrations.omarchyShell
                                   ? qsTr("Cortland is the default terminal: Super+Return and anything else that asks xdg-terminal-exec opens it.")
                                   : qsTr("Cortland is the default terminal: anything that asks xdg-terminal-exec opens it."))
                                : qsTr("The default terminal is %1. Making Cortland the default puts it first in ~/.config/xdg-terminals.list, keeping the others below it in order (a stowed file is written through its link). Cortland records the list first, so Restore can undo it later.")
                                      .arg(integrations.defaultTerminal.length > 0 ? integrations.defaultTerminal.replace(/\.desktop$/, "") : qsTr("not set")))
                                + (integrations.omarchyShell
                                   ? " " + qsTr("\"omarchy default terminal\" also switches terminals, but it rewrites the whole list with one entry.")
                                   : "")
                        }
                        Help {
                            objectName: "terminalDesktopLists"
                            visible: integrations.terminalChooser && integrations.desktopTerminalLists.length > 0
                            color: appTheme.warning
                            text: qsTr("xdg-terminal-exec reads %1 before ~/.config/xdg-terminals.list. Cortland only changes xdg-terminals.list, so a terminal listed there still wins.")
                                  .arg(integrations.desktopTerminalLists.join(", "))
                        }
                        Help {
                            visible: integrations.terminalChooser && !integrations.desktopFileInstalled
                            text: qsTr("Install Cortland first (bin/install, or the package): xdg-terminal-exec needs its cortland.desktop.")
                        }
                        Help {
                            objectName: "terminalLegacy"
                            visible: integrations.terminalChooser && integrations.terminalUndo === "legacy"
                            text: qsTr("Cortland is first in ~/.config/xdg-terminals.list, but it has no record of the list from before (an older build made that change), so it can't say what you used before and won't guess. To switch back, move or delete the cortland.desktop line in that file.")
                        }
                        RowLayout {
                            visible: integrations.terminalChooser
                            spacing: 8
                            // Each opens a preview below; nothing changes
                            // until the preview's own button is pressed.
                            Button {
                                objectName: "terminalMakeDefault"
                                visible: !integrations.isDefaultTerminal
                                enabled: integrations.desktopFileInstalled && dialog.terminalAction === ""
                                text: qsTr("Make Cortland the Default Terminal…")
                                onClicked: dialog.previewTerminal("default")
                            }
                            Button {
                                objectName: "terminalRestore"
                                visible: integrations.terminalUndo === "history"
                                enabled: dialog.terminalAction === ""
                                flat: true
                                text: integrations.previousTerminal.length > 0
                                      ? qsTr("Restore %1…").arg(integrations.previousTerminal.replace(/\.desktop$/, ""))
                                      : qsTr("Restore Previous Terminal…")
                                onClicked: dialog.previewTerminal("restore")
                            }
                        }
                        // What the button will change and keep, read from the
                        // list as it is now.
                        Rectangle {
                            objectName: "terminalPreview"
                            visible: dialog.terminalAction !== ""
                            Layout.fillWidth: true
                            implicitHeight: terminalPreviewColumn.implicitHeight + 16
                            radius: Math.min(8, appTheme.radius)
                            color: "transparent"
                            border.color: dialog.terminalPlan.ok ? appTheme.surface0 : appTheme.warning
                            ColumnLayout {
                                id: terminalPreviewColumn
                                anchors.fill: parent
                                anchors.margins: 12
                                spacing: 4
                                Label {
                                    objectName: "terminalPreviewTitle"
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    font.weight: Font.Medium
                                    text: !dialog.terminalPlan.ok
                                          ? (dialog.terminalAction === "restore" ? qsTr("Can't restore safely") : qsTr("Can't make Cortland the default safely"))
                                          : !dialog.terminalPlan.write
                                            ? qsTr("Nothing to change")
                                            : dialog.terminalAction === "restore" ? qsTr("Restoring will:") : qsTr("Making Cortland the default will:")
                                }
                                Label {
                                    objectName: "terminalPreviewError"
                                    visible: !dialog.terminalPlan.ok
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    font.pixelSize: 12
                                    color: appTheme.warning
                                    text: dialog.terminalPlan.error || ""
                                }
                                Repeater {
                                    model: dialog.terminalPlan.changes || []
                                    delegate: Label {
                                        required property string modelData
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        font.pixelSize: 12
                                        text: "–  " + modelData
                                    }
                                }
                                Label {
                                    visible: (dialog.terminalPlan.keeps || []).length > 0
                                    Layout.topMargin: 4
                                    font.pixelSize: 12
                                    opacity: 0.6
                                    text: qsTr("It keeps:")
                                }
                                Repeater {
                                    model: dialog.terminalPlan.keeps || []
                                    delegate: Label {
                                        required property string modelData
                                        Layout.fillWidth: true
                                        wrapMode: Text.WordWrap
                                        font.pixelSize: 12
                                        opacity: 0.6
                                        text: "–  " + modelData
                                    }
                                }
                                Label {
                                    objectName: "terminalPreviewResult"
                                    visible: text.length > 0
                                    Layout.topMargin: 4
                                    Layout.fillWidth: true
                                    wrapMode: Text.WordWrap
                                    font.pixelSize: 12
                                    text: dialog.terminalPlan.result || ""
                                }
                                RowLayout {
                                    Layout.topMargin: 4
                                    Layout.alignment: Qt.AlignRight
                                    spacing: 8
                                    Button {
                                        objectName: "terminalPreviewCancel"
                                        flat: true
                                        text: dialog.terminalPlan.ok && dialog.terminalPlan.write ? qsTr("Cancel") : qsTr("Close")
                                        onClicked: dialog.terminalAction = ""
                                    }
                                    Button {
                                        objectName: "terminalPreviewConfirm"
                                        // "Nothing to change" with a record
                                        // left over: Restore clears it.
                                        visible: dialog.terminalPlan.ok === true
                                                 && (dialog.terminalPlan.write === true || dialog.terminalAction === "restore")
                                        text: dialog.terminalAction === "restore"
                                              ? (dialog.terminalPlan.write ? qsTr("Restore") : qsTr("Forget the Record"))
                                              : qsTr("Make Default")
                                        flat: true
                                        highlighted: true
                                        onClicked: dialog.confirmTerminal()
                                    }
                                }
                            }
                        }

                        Label {
                            visible: integrations.lastError.length > 0 || integrations.message.length > 0
                            Layout.fillWidth: true
                            Layout.topMargin: 10
                            wrapMode: Text.WordWrap
                            color: integrations.lastError.length > 0 ? appTheme.error : appTheme.foreground
                            text: integrations.lastError.length > 0 ? integrations.lastError : integrations.message
                        }

                        // install.sh --uninstall takes out Cortland's own
                        // files, not what it added elsewhere: each is undone
                        // where it was made.
                        Heading { text: qsTr("Before you uninstall") }
                        Help {
                            objectName: "uninstallGuidance"
                            text: qsTr("Uninstalling removes Cortland's own files. What it added to your desktop and your agents stays until you undo it here:")
                        }
                        Help {
                            visible: integrations.omarchyShell
                            text: integrations.barWidgetInstalled
                                  ? qsTr("–  Bar widget: press Remove under Omarchy bar above.")
                                  : qsTr("–  Bar widget: not installed.")
                        }
                        Help {
                            visible: integrations.terminalChooser
                            text: integrations.terminalUndo === "history"
                                  ? qsTr("–  Default terminal: press Restore under Default terminal above.")
                                  : integrations.terminalUndo === "legacy"
                                    ? qsTr("–  Default terminal: edit ~/.config/xdg-terminals.list as described above.")
                                    : qsTr("–  Default terminal: nothing of Cortland's to undo.")
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 8
                            Help {
                                Layout.fillWidth: true
                                text: qsTr("–  Agent hooks: Preferences → Agents, each agent's Remove…, which shows what it will change first.")
                            }
                            Button {
                                objectName: "uninstallOpenAgents"
                                flat: true
                                text: qsTr("Open Agents")
                                onClicked: { dialog.page = dialog.agentsPage; pageScroll.contentItem.contentY = 0 }
                            }
                        }
                        Help {
                            visible: integrations.waybar || integrations.hyprland
                            text: qsTr("–  The Waybar module and keyboard shortcut you pasted: delete them from your own config.")
                        }
                    }

                    // --- Remote ----------------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        RowLayout {
                            Layout.fillWidth: true
                            Layout.topMargin: 14
                            Label {
                                Layout.fillWidth: true
                                text: qsTr("Enable remote API")
                                font.pixelSize: 13
                                font.weight: Font.DemiBold
                            }
                            Switch {
                                id: remoteSwitch
                                checked: dialog.flag("remote", "enabled", false)
                                onToggled: {
                                    config.setBool("remote", "enabled", checked)
                                    desktop.setRemoteApiEnabled(checked)
                                }
                                Connections {
                                    target: dialog
                                    function onConfigRevisionChanged() {
                                        remoteSwitch.checked = dialog.flag("remote", "enabled", false)
                                    }
                                }
                            }
                        }
                        Help {
                            text: qsTr("Runs cortland-api on a private Unix socket accessible only to tailscaled (root). Off by default. Every command is logged to ~/.local/state/cortland/api.log.")
                        }

                        Heading { text: qsTr("Publish over Tailscale") }
                        Help {
                            text: qsTr("Run this once in a terminal to expose the API on your tailnet over HTTPS. It needs sudo: Tailscale only lets root publish a Unix socket. Tailscale keeps the setting across restarts. Cortland doesn't run it for you because it changes your machine's Tailscale config.")
                        }
                        Snippet {
                            readonly property string runtimeDir: desktop.runtimeDir()
                            text: "sudo tailscale serve --bg --https=8443 unix:" + (runtimeDir.length > 0 ? runtimeDir : "$XDG_RUNTIME_DIR") + "/cortland/api.sock"
                        }

                        Heading { text: qsTr("Pair a device") }
                        Help {
                            objectName: "remotePairHelp"
                            text: qsTr("Every request must carry this machine's API token as \"Authorization: Bearer <token>\". Run this in a terminal outside any sandbox to print it, then paste it into the app or script. It's kept in ~/.local/state/cortland/api-token, which no sandboxed pane can read. Requests from this machine itself are refused, token or not. Run cortland-api --rotate-token to unpair every device.")
                        }
                        Snippet {
                            objectName: "remotePairCommand"
                            text: "cortland-api --print-token"
                        }

                        Heading { text: qsTr("Allowed logins") }
                        GlobField {
                            section: "remote"
                            key: "allowed_logins"
                            placeholderText: qsTr("Empty = this machine's Tailscale owner")
                        }
                        Help {
                            text: qsTr("Comma-separated Tailscale logins allowed to send requests. Leave empty to allow only the desktop owner's Tailscale login.")
                        }

                        Heading { text: qsTr("Allowed origins") }
                        GlobField {
                            section: "remote"
                            key: "allowed_origins"
                            placeholderText: qsTr("e.g. https://homelab.example.ts.net")
                        }
                        Help {
                            text: qsTr("Comma-separated browser origins (for a PWA). Leave empty to refuse all browser Origin headers while still allowing curl and backend clients.")
                        }

                        Heading { text: qsTr("Remote hosts (cortlandd)") }
                        Help {
                            text: qsTr("Per-host auto-update preference for Cortland-managed ~/.local/share/cortland/remote/ installs. Off by default.")
                        }
                        Repeater {
                            model: {
                                void dialog.configRevision
                                return config.value("remote", "hosts", [])
                            }
                            delegate: RowLayout {
                                required property var modelData
                                Layout.fillWidth: true
                                Label {
                                    Layout.fillWidth: true
                                    text: (modelData.name || modelData.host || "") + " — " + qsTr("Always update on this host")
                                    font.pixelSize: 12
                                }
                                Switch {
                                    checked: Boolean(modelData.always_update)
                                    onToggled: config.setRemoteHostAlwaysUpdate(modelData.name || modelData.host || "", checked)
                                }
                            }
                        }
                    }

                    // --- About -----------------------------------------------------------------
                    ColumnLayout {
                        spacing: 6
                        Heading { text: qsTr("Build") }
                        Label {
                            objectName: "aboutVersion"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            text: qsTr("Cortland %1, build %2").arg(diagnostics.version).arg(diagnostics.buildId)
                        }
                        Label {
                            objectName: "aboutInstall"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            font.pixelSize: 12
                            text: diagnostics.installKind === "appimage"
                                  ? qsTr("Installed as: AppImage (in ~/.local/share/cortland/app)")
                                  : diagnostics.installKind === "package"
                                    ? qsTr("Installed as: Arch package (pacman)")
                                    : qsTr("Installed as: a build directory or a copy made by hand")
                        }
                        Label {
                            objectName: "aboutRenderer"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            font.pixelSize: 12
                            text: diagnostics.renderer.length > 0
                                  ? qsTr("Renderer: %1 (in use by this window)").arg(diagnostics.renderer)
                                  : qsTr("Renderer: not known yet")
                        }
                        Help { text: qsTr("In a terminal, cortland --version prints the version, and cortland doctor prints the report below.") }

                        Heading { text: qsTr("Diagnostics") }
                        Help {
                            text: qsTr("A read-only report of what Cortland can see: versions, what's installed, and whether cortlandd answers. It leaves out paths, user names, keys, settings and pane text, so it's safe to paste into a bug report. Nothing is sent anywhere; Copy diagnostics puts exactly this text on the clipboard.")
                        }
                        // The report as a table, in the app's own font, as tall as it
                        // needs (the page scrolls). `text` is exactly what Copy
                        // diagnostics copies.
                        Rectangle {
                            id: reportView
                            objectName: "aboutReport"
                            readonly property string text: diagnostics.report
                            Layout.fillWidth: true
                            Layout.topMargin: 6
                            implicitHeight: reportRows.implicitHeight + 24
                            radius: Math.min(6, appTheme.radius)
                            color: appTheme.mantle
                            border.color: appTheme.surface0
                            Accessible.name: qsTr("Diagnostics report")
                            Label {
                                anchors.centerIn: parent
                                visible: diagnostics.checks.length === 0
                                text: diagnostics.running ? qsTr("Checking…") : ""
                                opacity: 0.7
                            }
                            ColumnLayout {
                                id: reportRows
                                x: 14
                                y: 12
                                width: parent.width - 28
                                spacing: 0
                                Repeater {
                                    model: diagnostics.checks
                                    delegate: RowLayout {
                                        required property var modelData
                                        required property int index
                                        readonly property color tone: modelData.status === "ok" ? appTheme.success
                                            : modelData.status === "warn" ? appTheme.warning
                                            : modelData.status === "FAIL" ? appTheme.error : appTheme.overlay0
                                        Layout.fillWidth: true
                                        Layout.topMargin: index === 0 ? 0 : 7
                                        spacing: 12
                                        Rectangle {
                                            Layout.alignment: Qt.AlignTop
                                            Layout.topMargin: 1
                                            Layout.preferredWidth: 84
                                            implicitHeight: statusText.implicitHeight + 4
                                            radius: height / 2
                                            color: Qt.rgba(parent.tone.r, parent.tone.g, parent.tone.b, 0.16)
                                            Label {
                                                id: statusText
                                                anchors.centerIn: parent
                                                text: modelData.status === "FAIL" ? qsTr("failed") : modelData.status
                                                color: parent.parent.tone
                                                font.pixelSize: 11
                                                font.weight: Font.Medium
                                            }
                                        }
                                        Label {
                                            Layout.alignment: Qt.AlignTop
                                            Layout.preferredWidth: 170
                                            text: modelData.label
                                            font.weight: Font.Medium
                                            elide: Text.ElideRight
                                        }
                                        ColumnLayout {
                                            Layout.fillWidth: true
                                            Layout.alignment: Qt.AlignTop
                                            spacing: 2
                                            Label {
                                                Layout.fillWidth: true
                                                text: modelData.detail
                                                wrapMode: Text.WordWrap
                                                opacity: 0.85
                                            }
                                            Label {
                                                Layout.fillWidth: true
                                                visible: modelData.remedy.length > 0
                                                text: "→ " + modelData.remedy
                                                wrapMode: Text.WordWrap
                                                font.pixelSize: 12
                                                color: parent.parent.tone
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: 8
                            Button {
                                objectName: "aboutCopy"
                                text: qsTr("Copy diagnostics")
                                // Not while a run may replace the text shown.
                                enabled: diagnostics.report.length > 0 && !diagnostics.running
                                highlighted: true
                                onClicked: dialog.copyDiagnostics()
                                Keys.onReturnPressed: dialog.copyDiagnostics()
                                Keys.onEnterPressed: dialog.copyDiagnostics()
                            }
                            Button {
                                objectName: "aboutRefresh"
                                text: diagnostics.running ? qsTr("Checking…") : qsTr("Check again")
                                enabled: !diagnostics.running
                                flat: true
                                onClicked: dialog.refreshDiagnostics()
                                Keys.onReturnPressed: dialog.refreshDiagnostics()
                                Keys.onEnterPressed: dialog.refreshDiagnostics()
                            }
                            Label {
                                objectName: "aboutSummary"
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                                font.pixelSize: 12
                                opacity: 0.7
                                visible: !diagnostics.running && diagnostics.report.length > 0
                                text: qsTr("%1 failed, %2 to look at").arg(diagnostics.failures).arg(diagnostics.warnings)
                            }
                        }
                        Label {
                            objectName: "aboutCopied"
                            Layout.fillWidth: true
                            visible: dialog.copyFeedback.length > 0
                            wrapMode: Text.WordWrap
                            font.pixelSize: 12
                            color: appTheme.accent
                            text: dialog.copyFeedback
                            Accessible.role: Accessible.AlertMessage
                            Accessible.name: text
                        }

                        Heading { text: qsTr("Upgrade and roll back") }
                        Help {
                            objectName: "aboutUpgradeIntro"
                            text: qsTr("Upgrade the way you installed, so you keep one copy. install.sh chooses the channel itself: on Arch (pacman and makepkg found) it builds the Arch package; anywhere else, or with --appimage, it installs the AppImage. An AppImage install on Arch needs --appimage every time, or the next run adds the package beside it.")
                        }
                        Label {
                            Layout.fillWidth: true
                            Layout.topMargin: 6
                            font.pixelSize: 12
                            font.weight: Font.DemiBold
                            text: diagnostics.installKind === "package" ? qsTr("Arch package (this copy)") : qsTr("Arch package")
                        }
                        Help { text: qsTr("Upgrade to the latest release (makepkg builds it, then asks for sudo to install):") }
                        Snippet { text: dialog.installCommand }
                        Help { text: qsTr("Roll back, or install a given release, with --version and that release's tag. If the installer says there's no PKGBUILD for it, that release can't be built as a package this way.") }
                        Snippet { text: dialog.installCommand + " -s -- --version vX.Y.Z" }
                        Label {
                            Layout.fillWidth: true
                            Layout.topMargin: 6
                            font.pixelSize: 12
                            font.weight: Font.DemiBold
                            text: diagnostics.installKind === "appimage" ? qsTr("AppImage (this copy)") : qsTr("AppImage")
                        }
                        Help { text: qsTr("Upgrade (downloads the release, checks its SHA-256 and unpacks it into ~/.local/share/cortland/app):") }
                        Snippet { text: dialog.installCommand + " -s -- --appimage" }
                        Help { text: qsTr("Roll back with --version. Older builds are deleted once nothing runs from them, so rolling back downloads that release again.") }
                        Snippet { text: dialog.installCommand + " -s -- --appimage --version vX.Y.Z" }
                        Help {
                            visible: diagnostics.installKind === "build"
                            text: qsTr("Running from a checkout: check out the release tag (git checkout vX.Y.Z) and run bin/install again.")
                        }

                        Label {
                            Layout.fillWidth: true
                            Layout.topMargin: 6
                            font.pixelSize: 12
                            font.weight: Font.DemiBold
                            text: qsTr("Sessions and cortlandd")
                        }
                        Help {
                            objectName: "aboutSessions"
                            text: qsTr("Installing while Cortland is open is safe; quit and reopen it to switch builds. On reopening, the new build takes over cortlandd and keeps your panes. If the hand-over fails, Cortland keeps the cortlandd that is running and this report shows it as a different build. A cortlandd from before protocol v2 asks whether to keep or end its sessions. Rolling back to a release with an older cortlandd protocol may not keep panes: finish or save the work in them first.")
                        }
                        Label {
                            Layout.fillWidth: true
                            Layout.topMargin: 6
                            font.pixelSize: 12
                            font.weight: Font.DemiBold
                            text: qsTr("Before you switch")
                        }
                        Help {
                            objectName: "aboutBackup"
                            text: qsTr("Back up your settings first: an older build may not understand settings a newer one added. Settings live in ~/.config/cortland and the saved layout in ~/.local/state/cortland; --uninstall keeps both. Agent hooks stay in each agent's own settings.")
                        }
                        Snippet { text: "cp -a ~/.config/cortland ~/.config/cortland.bak" }
                    }
                }
            }

            // The file's own error, so a broken edit by hand isn't a mystery.
            Label {
                visible: config.error.length > 0
                Layout.fillWidth: true
                Layout.leftMargin: 28
                Layout.rightMargin: 28
                wrapMode: Text.WordWrap
                color: appTheme.error
                font.pixelSize: 12
                text: qsTr("config.toml doesn't parse, so these may not apply: %1").arg(config.error)
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.margins: 12
                Label {
                    Layout.fillWidth: true
                    Layout.leftMargin: 16
                    opacity: 0.5
                    font.pixelSize: 11
                    elide: Text.ElideMiddle
                    text: qsTr("Saved to %1 as you change them").arg(config.path)
                }
                Button {
                    text: qsTr("Close")
                    flat: true
                    onClicked: dialog.close()
                }
            }
        }
    }
}
