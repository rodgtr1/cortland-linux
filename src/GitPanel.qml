import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// The Git panel, laid out as on the Mac: the branch with ahead/behind counts,
// Stage All / Unstage All and Pull / Push, the uncommitted files with a
// Stage or Unstage button each, a read-only "Changes vs <default>" list when
// the branch has committed work, and the commit box at the bottom.
Item {
    id: panel
    // The directory whose repository is shown: the focused pane's.
    property string directory: ""
    // Whether the panel is on screen; hidden, the model only marks itself stale.
    property bool shown: false
    // A file path to open in the person's editor.
    signal openFile(string path)
    // A changes pane on this repository, scrolled to `path`.
    signal showChanges(string root, string sourceKind, string defaultBranch, string path)

    onDirectoryChanged: gitModel.setDirectory(directory)
    onShownChanged: { gitModel.panelVisible = shown; prModel.panelVisible = shown }
    Component.onCompleted: {
        gitModel.setDirectory(directory)
        gitModel.panelVisible = shown
        prModel.panelVisible = shown
    }

    readonly property bool gitMissing: gitModel.gitMissingMessage.length > 0
    readonly property bool hasRepository: !gitMissing && gitModel.repositoryRoot.length > 0

    function statusColor(letter) {
        switch (letter) {
        case "M": return appTheme.warning
        case "A": return appTheme.success
        case "D": return appTheme.error
        case "R": case "C": return appTheme.accent
        case "U": return appTheme.palette(5)
        default: return appTheme.foreground
        }
    }
    function commitNow() {
        if (commitField.text.trim().length > 0 && gitModel.operation.length === 0)
            gitModel.commit(commitField.text)
    }
    function confirmDiscard(file) {
        discardDialog.file = file
        discardDialog.open()
    }

    Connections {
        target: gitModel
        function onCommitted() { commitField.text = "" }
        function onOperationFinished(title, success, output) {
            // A successful commit needs no sheet: the list empties and the box clears.
            if (success && title === qsTr("Commit")) return
            resultDialog.show(title, success, output)
        }
    }

    component SmallButton: Rectangle {
        id: sb
        property string label
        property bool primary: false
        signal clicked()
        implicitWidth: sbText.implicitWidth + 16
        implicitHeight: Math.round(24 * config.sidebarTextScale)
        radius: Math.min(4, appTheme.radius)
        color: primary ? appTheme.accent : sbHover.hovered && enabled ? Qt.lighter(appTheme.background, 1.4) : appTheme.background
        border.color: primary ? "transparent" : appTheme.surface0
        opacity: enabled ? 1 : 0.5
        Text {
            id: sbText
            anchors.centerIn: parent
            text: sb.label
            color: sb.primary ? appTheme.accentForeground : appTheme.foreground
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
        }
        HoverHandler { id: sbHover; cursorShape: sb.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor }
        TapHandler { onTapped: if (sb.enabled) sb.clicked() }
    }

    // Status letter, file name, and its directory in muted text.
    component FileRow: Rectangle {
        id: fr
        required property var file
        property bool selected: false
        default property alias trailing: trailingSlot.data
        signal clicked()
        signal menuRequested(real x, real y)
        height: Math.round(24 * config.sidebarTextScale)
        color: selected ? appTheme.surface0 : frHover.hovered ? Qt.lighter(appTheme.mantle, 1.25) : "transparent"
        HoverHandler { id: frHover }
        TapHandler { acceptedButtons: Qt.LeftButton; onTapped: fr.clicked() }
        TapHandler {
            acceptedButtons: Qt.RightButton
            onTapped: (point) => fr.menuRequested(point.position.x, point.position.y)
        }
        ToolTip.visible: frHover.hovered
        ToolTip.delay: 800
        ToolTip.text: fr.file.statusName + ": " + fr.file.path
                      + (fr.file.originalPath ? "\n" + qsTr("from %1").arg(fr.file.originalPath) : "")

        Text {
            id: letter
            x: 0
            width: 30
            anchors.verticalCenter: parent.verticalCenter
            horizontalAlignment: Text.AlignHCenter
            text: fr.file.status
            color: panel.statusColor(fr.file.status)
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }
        Text {
            anchors.left: letter.right
            anchors.leftMargin: 2
            anchors.right: trailingSlot.left
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            textFormat: Text.StyledText
            elide: Text.ElideRight
            // The directory truncates first; the name is never cut while it fits.
            text: fr.file.fileName.replace(/&/g, "&amp;").replace(/</g, "&lt;")
                  + (fr.file.directory.length > 0
                     ? "&nbsp;&nbsp;<font color='" + appTheme.overlay0 + "' size='1'>"
                       + fr.file.directory.replace(/&/g, "&amp;").replace(/</g, "&lt;") + "</font>"
                     : "")
            color: appTheme.foreground
            font.pixelSize: Math.round(13 * config.sidebarTextScale)
        }
        Row {
            id: trailingSlot
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
        }
    }

    // --- header: branch, ahead/behind, status, refresh ---------------------------------
    Text {
        visible: panel.gitMissing
        x: 12
        y: 12
        width: parent.width - 24
        text: gitModel.gitMissingMessage
        color: appTheme.overlay0
        font.pixelSize: Math.round(12 * config.sidebarTextScale)
        wrapMode: Text.WordWrap
    }

    Rectangle {
        id: header
        visible: !panel.gitMissing
        width: parent.width
        height: Math.round(50 * config.sidebarTextScale)
        color: appTheme.crust

        Column {
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - 48
            spacing: 2
            Row {
                spacing: 6
                width: parent.width
                Text {
                    id: branchText
                    width: Math.min(implicitWidth, parent.width - syncText.implicitWidth - 6)
                    text: panel.hasRepository ? (gitModel.branch.length > 0 ? gitModel.branch : qsTr("unknown"))
                                              : qsTr("No repository")
                    color: panel.hasRepository ? appTheme.accent : appTheme.overlay0
                    font.pixelSize: Math.round(13 * config.sidebarTextScale)
                    font.weight: Font.DemiBold
                    elide: Text.ElideMiddle
                }
                Text {
                    id: syncText
                    anchors.verticalCenter: branchText.verticalCenter
                    text: (gitModel.ahead > 0 ? "↑" + gitModel.ahead : "")
                          + (gitModel.ahead > 0 && gitModel.behind > 0 ? " " : "")
                          + (gitModel.behind > 0 ? "↓" + gitModel.behind : "")
                    color: appTheme.warning
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    font.weight: Font.DemiBold
                    HoverHandler { id: syncHover }
                    ToolTip.visible: syncHover.hovered && text.length > 0
                    ToolTip.text: qsTr("%1 to push, %2 to pull from %3")
                                  .arg(gitModel.ahead).arg(gitModel.behind).arg(gitModel.upstream)
                }
            }
            Text {
                width: parent.width
                elide: Text.ElideRight
                text: !panel.hasRepository ? qsTr("The focused pane isn't in a git repository.")
                      : gitModel.error.length > 0 ? gitModel.error
                      : gitModel.clean ? qsTr("Working tree clean")
                      : gitModel.files.length === 1 ? qsTr("1 change")
                      : qsTr("%1 changes").arg(gitModel.files.length)
                color: !panel.hasRepository ? appTheme.overlay0
                       : gitModel.error.length > 0 ? appTheme.error
                       : gitModel.clean ? appTheme.success : appTheme.warning
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
            }
        }

        // Refresh; spins while a refresh runs.
        Item {
            visible: panel.hasRepository
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            width: 24
            height: Math.round(24 * config.sidebarTextScale)
            VectorIcon {
                id: refreshIcon
                anchors.centerIn: parent
                width: 16
                height: 16
                svg: '<path d="M20 11a8 8 0 1 0-2.3 5.7"/><path d="M20 4v7h-7"/>'
                color: refreshHover.hovered ? appTheme.foreground : appTheme.overlay0
                strokeWidth: 2
                RotationAnimation on rotation {
                    running: gitModel.loading
                    from: 0; to: 360; duration: 900; loops: Animation.Infinite
                    onRunningChanged: if (!running) refreshIcon.rotation = 0
                }
            }
            HoverHandler { id: refreshHover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: gitModel.refresh() }
            ToolTip.visible: refreshHover.hovered
            ToolTip.delay: 600
            ToolTip.text: qsTr("Refresh")
        }
    }

    // --- Stage All / Unstage All, Pull / Push ------------------------------------------
    GridLayout {
        id: buttons
        visible: panel.hasRepository
        anchors.top: header.bottom
        anchors.topMargin: 8
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 12
        anchors.rightMargin: 12
        columns: 2
        rowSpacing: 4
        columnSpacing: 8
        uniformCellWidths: true

        SmallButton {
            Layout.fillWidth: true
            label: qsTr("Stage All")
            enabled: !gitModel.clean
            onClicked: gitModel.stageAll()
        }
        SmallButton {
            Layout.fillWidth: true
            label: qsTr("Unstage All")
            enabled: gitModel.stagedCount > 0
            onClicked: gitModel.unstageAll()
        }
        SmallButton {
            Layout.fillWidth: true
            label: gitModel.operation === "pull" ? qsTr("Pulling…")
                   : gitModel.behind > 0 ? qsTr("Pull (%1)").arg(gitModel.behind) : qsTr("Pull")
            enabled: gitModel.operation.length === 0
            onClicked: gitModel.pull()
        }
        SmallButton {
            Layout.fillWidth: true
            label: gitModel.operation === "push" ? qsTr("Pushing…")
                   : gitModel.ahead > 0 ? qsTr("Push (%1)").arg(gitModel.ahead) : qsTr("Push")
            enabled: gitModel.operation.length === 0
            onClicked: gitModel.push()
        }
    }

    // --- Pull request (gh) --------------------------------------------------------------
    // Nothing for a repository gh can't serve (not on GitHub, the default
    // branch, a remote workspace); one hint line when gh is missing or logged
    // out; else Open PR, or the PR with its checks and review state.
    Item {
        id: prSection
        readonly property string st: prModel.state
        // Checks and the send buttons only matter while the PR can still change.
        readonly property bool prOpen: st === "pullRequest" && prModel.prState !== "closed" && prModel.prState !== "merged"
        readonly property bool shown: panel.hasRepository
                                      && (st === "missing" || st === "unauthenticated" || st === "none"
                                          || st === "pullRequest" || st === "error")
        visible: shown
        anchors.top: buttons.bottom
        anchors.topMargin: shown ? 10 : 0
        anchors.left: parent.left
        anchors.right: parent.right
        height: shown ? prColumn.implicitHeight + 8 : 0

        Rectangle { width: parent.width; height: 1; color: appTheme.surface0 }
        Column {
            id: prColumn
            x: 12
            y: 8
            width: parent.width - 24
            spacing: 4

            Text {
                width: parent.width
                text: qsTr("Pull request").toLocaleUpperCase(Qt.locale())
                color: appTheme.overlay0
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
                font.weight: Font.DemiBold
            }
            // gh missing or logged out: the one line that says what to do.
            Text {
                visible: prModel.hint.length > 0
                width: parent.width
                wrapMode: Text.WordWrap
                text: prModel.hint
                color: appTheme.overlay0
                font.pixelSize: Math.round(12 * config.sidebarTextScale)
            }
            Text {
                visible: prSection.st === "error"
                width: parent.width
                elide: Text.ElideRight
                text: prModel.error
                color: appTheme.error
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
                HoverHandler { id: prErrorHover }
                ToolTip.visible: prErrorHover.hovered
                ToolTip.text: prModel.error
            }
            SmallButton {
                visible: prSection.st === "none"
                width: parent.width
                label: prModel.operation === "create" ? qsTr("Opening PR…") : qsTr("Open PR…")
                enabled: prModel.operation.length === 0
                onClicked: prDialog.ask()
            }

            // #N title: opens the PR in the browser.
            Text {
                visible: prSection.st === "pullRequest"
                width: parent.width
                elide: Text.ElideRight
                text: "#" + prModel.number + " " + prModel.title
                color: prTitleHover.hovered ? appTheme.accent : appTheme.foreground
                font.pixelSize: Math.round(13 * config.sidebarTextScale)
                font.underline: prTitleHover.hovered
                HoverHandler { id: prTitleHover; cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: prModel.openInBrowser() }
                ToolTip.visible: prTitleHover.hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Open in browser: %1").arg(prModel.url)
            }
            // State · checks · review decision.
            Row {
                visible: prSection.st === "pullRequest"
                spacing: 8
                Text {
                    text: prModel.prState === "draft" ? qsTr("Draft")
                          : prModel.prState === "merged" ? qsTr("Merged")
                          : prModel.prState === "closed" ? qsTr("Closed") : qsTr("Open")
                    color: prModel.prState === "merged" ? appTheme.palette(5)
                           : prModel.prState === "closed" ? appTheme.error
                           : prModel.prState === "draft" ? appTheme.overlay0 : appTheme.success
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    font.weight: Font.DemiBold
                }
                Text {
                    id: checksText
                    visible: prSection.prOpen && prModel.checks.length > 0
                    textFormat: Text.StyledText
                    text: (prModel.passed > 0 ? "<font color='" + appTheme.success + "'>✓ " + prModel.passed + "</font>  " : "")
                          + (prModel.failed > 0 ? "<font color='" + appTheme.error + "'>✗ " + prModel.failed + "</font>  " : "")
                          + (prModel.pending > 0 ? "<font color='" + appTheme.warning + "'>● " + prModel.pending + "</font>" : "")
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    HoverHandler { id: checksHover }
                    ToolTip.visible: checksHover.hovered
                    ToolTip.text: qsTr("✓ passed   ✗ failed   ● running") + "\n\n" + prModel.checks.map(c => (c.state === "passed" ? "✓ " : c.state === "failed" ? "✗ "
                                                          : c.state === "pending" ? "● " : "– ") + c.name).join("\n")
                }
                Text {
                    visible: prSection.prOpen && prModel.checks.length === 0
                    text: qsTr("No checks")
                    color: appTheme.overlay0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                }
                Text {
                    visible: prSection.prOpen && prModel.reviewDecision.length > 0
                    text: prModel.reviewDecision === "APPROVED" ? qsTr("Approved")
                          : prModel.reviewDecision === "CHANGES_REQUESTED" ? qsTr("Changes requested")
                          : qsTr("Review required")
                    color: prModel.reviewDecision === "APPROVED" ? appTheme.success
                           : prModel.reviewDecision === "CHANGES_REQUESTED" ? appTheme.error : appTheme.overlay0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                }
            }
            SmallButton {
                visible: prSection.prOpen && prModel.failed > 0
                width: parent.width
                label: prModel.operation === "failures" ? qsTr("Fetching logs…") : qsTr("Send failures to agent")
                enabled: prModel.operation.length === 0
                onClicked: prModel.sendFailuresToAgent()
            }
            SmallButton {
                visible: prSection.prOpen
                width: parent.width
                label: prModel.operation === "reviews" ? qsTr("Fetching comments…") : qsTr("Send review comments to agent")
                enabled: prModel.operation.length === 0
                onClicked: prModel.sendReviewCommentsToAgent()
            }
            Text {
                id: handoffNote
                visible: text.length > 0
                width: parent.width
                wrapMode: Text.WordWrap
                color: appTheme.overlay0
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
                Timer { id: handoffClear; interval: 8000; onTriggered: handoffNote.text = "" }
                Connections {
                    target: prModel
                    function onHandedOff(note) { handoffNote.text = note; handoffClear.restart() }
                }
            }
        }
    }

    PullRequestDialog { id: prDialog }

    // --- the project's checks (verify.h) ---------------------------------------------------
    // The same results as the changes pane's Checks row, and Run checks.
    // Hidden when the repository has nothing to run.
    Item {
        id: checksSection
        readonly property string root: panel.hasRepository ? gitModel.repositoryRoot : ""
        readonly property var vs: { verifyModel.revision; return verifyModel.stateFor(root) }
        readonly property string status: vs.status || "off"
        readonly property var checks: vs.checks || []
        readonly property bool shown: root.length > 0 && status !== "off"
        onRootChanged: if (root.length > 0) verifyModel.refresh(root)
        Connections {
            target: gitModel
            // A verify.toml added, edited or committed changes what runs.
            function onChanged() { if (checksSection.root.length > 0) verifyModel.refresh(checksSection.root) }
        }
        function symbol(state) {
            switch (state) {
            case "passed": return "✓"
            case "failed": case "timedOut": return "✗"
            case "running": return "●"
            case "queued": return "○"
            default: return "–"
            }
        }
        function tone(state) {
            switch (state) {
            case "passed": return appTheme.success
            case "failed": case "timedOut": return appTheme.error
            case "running": return appTheme.warning
            default: return appTheme.overlay0
            }
        }

        visible: shown
        anchors.top: prSection.bottom
        anchors.topMargin: shown ? (prSection.shown ? 6 : 10) : 0
        anchors.left: parent.left
        anchors.right: parent.right
        height: shown ? checksColumn.implicitHeight + 8 : 0

        Rectangle { width: parent.width; height: 1; color: appTheme.surface0 }
        Column {
            id: checksColumn
            x: 12
            y: 8
            width: parent.width - 24
            spacing: 4
            Text {
                text: qsTr("Checks").toLocaleUpperCase(Qt.locale())
                color: appTheme.overlay0
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
                font.weight: Font.DemiBold
            }
            // ✓ test  ✗ lint  ● build, or why there's nothing to show.
            Text {
                id: checksLine
                width: parent.width
                elide: Text.ElideRight
                textFormat: Text.StyledText
                readonly property bool hasResults: (checksSection.status === "running" || checksSection.status === "done")
                                                   && checksSection.checks.length > 0
                text: hasResults
                      ? checksSection.checks.map(c => "<font color='" + checksSection.tone(c.state) + "'>"
                                                 + checksSection.symbol(c.state) + "</font> "
                                                 + c.name.replace(/&/g, "&amp;").replace(/</g, "&lt;")).join("&nbsp;&nbsp;&nbsp;")
                        + (checksSection.vs.stale ? "&nbsp;&nbsp;&nbsp;<font color='" + appTheme.overlay0 + "'>" + qsTr("(stale)") + "</font>" : "")
                      : checksSection.status === "idle" ? qsTr("Not run yet")
                      : checksSection.status === "checking" ? qsTr("Checking where .cortland/verify.toml came from…")
                      : checksSection.status === "untrusted" ? qsTr("Waiting for your OK to run .cortland/verify.toml")
                      : checksSection.status === "declined" ? qsTr("Checks off for this repo")
                      : (checksSection.vs.reason || "")
                color: checksSection.status === "error" || checksSection.status === "unavailable" ? appTheme.error
                       : hasResults ? appTheme.foreground : appTheme.overlay0
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
                opacity: hasResults && checksSection.vs.stale ? 0.7 : 1
                HoverHandler { id: checksLineHover }
                ToolTip.visible: checksLineHover.hovered && checksLine.hasResults
                ToolTip.delay: 400
                ToolTip.text: qsTr("✓ passed   ✗ failed   ● running   ○ waiting") + "\n\n"
                              + checksSection.checks.map(c => checksSection.symbol(c.state) + " " + c.name + ": " + c.command).join("\n")
                              + "\n\n" + qsTr("The changes pane shows each check's output.")
            }
            Text {
                visible: (checksSection.vs.note || "").length > 0
                width: parent.width
                wrapMode: Text.WordWrap
                text: checksSection.vs.note || ""
                color: appTheme.overlay0
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
            }
            SmallButton {
                visible: checksSection.status === "untrusted" || checksSection.status === "declined"
                width: parent.width
                label: checksSection.status === "declined" ? qsTr("Change…") : qsTr("Review…")
                onClicked: verifyModel.review(checksSection.root)
            }
            SmallButton {
                visible: checksSection.status === "idle" || checksSection.status === "done"
                         || checksSection.status === "running" || checksSection.status === "unavailable"
                width: parent.width
                label: checksSection.status === "running" ? qsTr("Running…") : qsTr("Run checks")
                enabled: checksSection.status !== "running"
                onClicked: verifyModel.run(checksSection.root)
            }
        }
    }

    // --- uncommitted files ---------------------------------------------------------------
    ListView {
        id: fileList
        visible: panel.hasRepository
        anchors.top: checksSection.bottom
        anchors.topMargin: 8
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: branchDiff.top
        clip: true
        model: gitModel.files
        boundsBehavior: Flickable.StopAtBounds
        // By path, not index: a refresh resets the list and its currentIndex.
        property string selectedPath: ""
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
        activeFocusOnTab: true

        // Up and Down move the selection; Enter shows its changes, as on the
        // Mac; Space stages or unstages it.
        function selectedIndex() {
            for (let i = 0; i < gitModel.files.length; ++i)
                if (gitModel.files[i].path === selectedPath) return i
            return -1
        }
        function step(delta) {
            const n = gitModel.files.length
            if (n === 0) return
            const i = Math.max(0, Math.min(n - 1, selectedIndex() + delta))
            selectedPath = gitModel.files[i].path
            positionViewAtIndex(i, ListView.Contain)
        }
        Keys.onPressed: (event) => {
            const i = selectedIndex()
            const f = i >= 0 ? gitModel.files[i] : null
            switch (event.key) {
            case Qt.Key_Down: step(1); break
            case Qt.Key_Up: step(-1); break
            case Qt.Key_Return:
            case Qt.Key_Enter:
                if (f) panel.showChanges(gitModel.repositoryRoot, "uncommitted", "", f.path)
                break
            case Qt.Key_Space:
                if (f) { if (f.staged) gitModel.unstage(f.path); else gitModel.stage(f.path) }
                break
            default:
                return
            }
            event.accepted = true
        }

        delegate: FileRow {
            id: row
            required property var modelData
            required property int index
            file: modelData
            width: ListView.view.width
            selected: fileList.selectedPath === modelData.path
            onClicked: {
                fileList.selectedPath = modelData.path
                fileList.forceActiveFocus()
                panel.showChanges(gitModel.repositoryRoot, "uncommitted", "", modelData.path)
            }
            onMenuRequested: (x, y) => {
                fileList.selectedPath = modelData.path
                fileMenu.file = modelData
                fileMenu.popup(row, x, y)
            }
            SmallButton {
                implicitWidth: Math.round(60 * config.sidebarTextScale)
                implicitHeight: Math.round(20 * config.sidebarTextScale)
                label: row.modelData.staged ? qsTr("Unstage") : qsTr("Stage")
                onClicked: row.modelData.staged ? gitModel.unstage(row.modelData.path)
                                                : gitModel.stage(row.modelData.path)
            }
        }

        Text {
            anchors.centerIn: parent
            visible: panel.hasRepository && gitModel.clean && !gitModel.loading
            text: qsTr("Nothing to commit")
            color: appTheme.overlay0
            font.pixelSize: Math.round(12 * config.sidebarTextScale)
        }
    }

    Menu {
        id: fileMenu
        property var file: null
        Material.roundedScale: appTheme.radius
        MenuItem {
            text: qsTr("Show Changes")
            enabled: fileMenu.file !== null
            onTriggered: panel.showChanges(gitModel.repositoryRoot, "uncommitted", "", fileMenu.file.path)
        }
        MenuItem {
            text: qsTr("Open in Editor")
            enabled: fileMenu.file !== null && !fileMenu.file.isDirectory && fileMenu.file.status !== "D"
            onTriggered: panel.openFile(gitModel.absolutePath(fileMenu.file.path))
        }
        MenuSeparator {}
        MenuItem {
            text: qsTr("Stage")
            enabled: fileMenu.file !== null && !fileMenu.file.staged
            onTriggered: gitModel.stage(fileMenu.file.path)
        }
        MenuItem {
            text: qsTr("Unstage")
            enabled: fileMenu.file !== null && fileMenu.file.staged
            onTriggered: gitModel.unstage(fileMenu.file.path)
        }
        MenuSeparator {}
        MenuItem {
            text: fileMenu.file && fileMenu.file.untracked ? qsTr("Delete…") : qsTr("Discard Changes…")
            onTriggered: panel.confirmDiscard(fileMenu.file)
        }
    }

    // --- Changes vs <default branch> ----------------------------------------------------
    Item {
        id: branchDiff
        readonly property bool shown: panel.hasRepository && gitModel.branchDiffBase.length > 0
                                      && gitModel.branchDiffFiles.length > 0
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: commitArea.top
        // A long list scrolls inside 220px rather than crowding out the files above.
        height: shown ? Math.min(28 + gitModel.branchDiffFiles.length * 24, 220) : 0
        visible: shown
        clip: true

        Rectangle { width: parent.width; height: 1; color: appTheme.surface0 }
        Text {
            id: branchDiffTitle
            x: 12
            y: 8
            text: qsTr("Changes vs %1").arg(gitModel.branchDiffBase).toLocaleUpperCase(Qt.locale())
            color: appTheme.overlay0
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }
        ListView {
            anchors.top: branchDiffTitle.bottom
            anchors.topMargin: 4
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            clip: true
            model: gitModel.branchDiffFiles
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
            delegate: FileRow {
                required property var modelData
                file: modelData
                width: ListView.view.width
                onClicked: panel.showChanges(gitModel.repositoryRoot, "branch", gitModel.branchDiffBase, modelData.path)
            }
        }
    }

    // --- commit box ---------------------------------------------------------------------
    Rectangle {
        id: commitArea
        visible: panel.hasRepository
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        // Tall enough for the label, box, and button at any text size.
        height: panel.hasRepository ? commitButton.y + commitButton.height + 10 : 0
        color: appTheme.crust

        Text {
            id: commitLabel
            x: 12
            y: 8
            text: qsTr("Commit Message")
            color: appTheme.foreground
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
            font.weight: Font.DemiBold
        }
        Text {
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: commitLabel.verticalCenter
            text: qsTr("%1 staged").arg(gitModel.stagedCount)
            color: appTheme.overlay0
            font.pixelSize: Math.round(11 * config.sidebarTextScale)
        }
        Rectangle {
            id: commitBox
            anchors.top: commitLabel.bottom
            anchors.topMargin: 4
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            height: Math.round(60 * config.sidebarTextScale)
            radius: Math.min(4, appTheme.radius)
            color: appTheme.background
            border.color: commitField.activeFocus ? appTheme.accent : appTheme.surface0

            ScrollView {
                anchors.fill: parent
                anchors.margins: 1
                TextArea {
                    id: commitField
                    wrapMode: TextEdit.Wrap
                    color: appTheme.foreground
                    selectionColor: appTheme.accent
                    selectedTextColor: appTheme.accentForeground
                    font.family: config.fontFamily
                    font.pixelSize: Math.round(12 * config.sidebarTextScale)
                    leftPadding: 6
                    rightPadding: 6
                    topPadding: 4
                    bottomPadding: 4
                    background: null
                    Text {
                        x: commitField.leftPadding
                        y: commitField.topPadding
                        visible: commitField.text.length === 0 && !commitField.preeditText
                        text: qsTr("Ctrl+Enter to commit")
                        color: appTheme.overlay0
                        font: commitField.font
                    }
                    // Only while the box has focus, so the shortcut never
                    // commits a draft from a terminal pane.
                    Keys.onPressed: (event) => {
                        if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                                && (event.modifiers & Qt.ControlModifier)) {
                            panel.commitNow()
                            event.accepted = true
                        }
                    }
                }
            }
        }
        SmallButton {
            id: generateButton
            visible: config.commitMessageProvider !== "off"
            anchors.top: commitBox.bottom
            anchors.topMargin: 8
            anchors.right: commitButton.left
            anchors.rightMargin: 6
            label: gitModel.operation === "generate" ? qsTr("Drafting…") : qsTr("Generate")
            enabled: !gitModel.clean && gitModel.operation.length === 0
            onClicked: gitModel.generateCommitMessage()
        }
        SmallButton {
            id: commitButton
            anchors.top: commitBox.bottom
            anchors.topMargin: 8
            anchors.right: parent.right
            anchors.rightMargin: 12
            implicitWidth: Math.round(80 * config.sidebarTextScale)
            primary: true
            label: gitModel.operation === "commit" ? qsTr("Committing…") : qsTr("Commit")
            enabled: commitField.text.trim().length > 0 && gitModel.operation.length === 0
            onClicked: panel.commitNow()
        }
    }

    Connections {
        target: gitModel
        function onCommitMessageGenerated(message, error) {
            if (message.length > 0) {
                commitField.text = message
                commitField.forceActiveFocus()
            } else if (error.length > 0) {
                resultDialog.show(qsTr("Generate commit message"), false, error)
            }
        }
    }

    // --- dialogs ------------------------------------------------------------------------
    ThemedDialog {
        id: discardDialog
        property var file: null
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        implicitWidth: Math.min(420, (parent ? parent.width : 500) - 80)
        Material.roundedScale: appTheme.radius
        title: !file ? "" : file.isDirectory ? qsTr("Delete untracked directory?")
               : file.untracked ? qsTr("Delete untracked file?") : qsTr("Discard changes?")
        Label {
            width: discardDialog.availableWidth
            wrapMode: Text.WordWrap
            text: !discardDialog.file ? ""
                  : discardDialog.file.isDirectory
                    ? qsTr("This permanently deletes the directory “%1” and everything in it. This cannot be undone.").arg(discardDialog.file.path)
                  : discardDialog.file.untracked
                    ? qsTr("This permanently deletes the untracked file “%1”. This cannot be undone.").arg(discardDialog.file.path)
                    : qsTr("All changes to “%1”, staged and unstaged, will be lost. This cannot be undone.").arg(discardDialog.file.path)
        }
        footer: DialogButtonBox {
            Button {
                text: qsTr("Cancel")
                flat: true
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            Button {
                text: discardDialog.file && discardDialog.file.untracked ? qsTr("Delete") : qsTr("Discard")
                flat: true
                Material.foreground: appTheme.error
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
        onAccepted: if (file) gitModel.discard(file.path)
    }

    // The result of a pull, push, or failed operation. Long output (a pull's
    // diffstat) scrolls in a capped box under a one-line summary.
    ThemedDialog {
        id: resultDialog
        property string output: ""
        property string summary: ""
        property bool long: false
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        standardButtons: Dialog.Ok
        implicitWidth: Math.min(520, (parent ? parent.width : 600) - 80)
        Material.roundedScale: appTheme.radius

        function show(title, success, text) {
            const trimmed = text.trim()
            const lines = trimmed.length > 0 ? trimmed.split("\n") : []
            resultDialog.title = success ? qsTr("%1 succeeded").arg(title) : qsTr("%1 failed").arg(title)
            output = trimmed
            long = lines.length > 4
            if (lines.length === 0) {
                summary = success ? qsTr("Done.") : qsTr("git gave no reason.")
            } else if (!long) {
                summary = trimmed
            } else {
                // The first line, plus git's "N files changed" tally when there is one.
                const first = lines.find(l => l.trim().length > 0) || ""
                const tally = [...lines].reverse().find(l => /files? changed/.test(l))
                summary = tally && tally.trim() !== first ? first + "\n" + tally.trim() : first
            }
            open()
        }

        Column {
            width: resultDialog.availableWidth
            spacing: 10
            Label {
                width: parent.width
                text: resultDialog.summary
                wrapMode: Text.WordWrap
            }
            Rectangle {
                visible: resultDialog.long
                width: parent.width
                height: Math.min(outputText.implicitHeight + 12, 240)
                radius: Math.min(4, appTheme.radius)
                color: appTheme.background
                border.color: appTheme.surface0
                ScrollView {
                    anchors.fill: parent
                    anchors.margins: 6
                    clip: true
                    TextEdit {
                        id: outputText
                        text: resultDialog.output
                        readOnly: true
                        selectByMouse: true
                        color: appTheme.foreground
                        selectionColor: appTheme.accent
                        font.family: config.fontFamily
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    }
                }
            }
        }
    }
}
