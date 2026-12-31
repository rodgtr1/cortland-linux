import QtQuick
import QtQuick.Controls
import Cortland

// One tab: its panes, placed by the split tree. Pane views are created once
// and only moved and resized as the tree changes, so splitting or closing a
// neighbor never restarts a shell.
Item {
    id: grid

    property string tabId: ""
    property var tree: ({})
    property string activePane: ""
    property string customTitle: ""
    property bool current: false
    // The Agents inbox's agent view: one headless session shown for now.
    // Its pane attaches without making the session a pane (keepHeadless),
    // takes no splits, and the tab is never saved.
    property bool agentView: false
    // The proof card is over the tabs: the panes, out of sight, take no keys,
    // clicks or drops until it closes.
    property bool covered: false
    enabled: !covered
    // Room above the panes (the agent view's bar).
    property int topInset: 0
    // Pane views by id, filled as delegates are created. Always replaced,
    // never changed in place, so bindings on it (activeView, title) update.
    property var views: ({})
    function setView(id, view) {
        const next = Object.assign({}, views)
        if (view) next[id] = view
        else delete next[id]
        views = next
    }
    readonly property int gap: 1
    readonly property var rects: {
        const r = paneLayout.rects(tree, width, Math.max(0, height - topInset), gap)
        if (topInset > 0)
            for (const id in r) r[id] = Object.assign({}, r[id], { y: r[id].y + topInset })
        return r
    }
    readonly property var dividerList: paneLayout.dividers(tree, width, Math.max(0, height - topInset), gap)
    readonly property var activeView: views[activePane] || null
    readonly property string title: {
        if (customTitle.length > 0) return customTitle
        const v = activeView
        if (!v) return ""
        if (!v.isTerminal) return v.paneTitle
        // "dotfiles (main)": the directory's name, and the branch when it is
        // in a git repository, as on the Mac. The root shows as "~".
        const dir = v.workingDirectory
        if (dir.length === 0) return ""
        const name = dir.split("/").filter(s => s.length > 0).pop() || "~"
        return v.branch.length > 0 ? name + " (" + v.branch + ")" : name
    }
    // The title on the tab, which marks unsaved edits itself: without the ●
    // that an editor puts before its own.
    readonly property string tabTitle: customTitle.length === 0 && activeView && activeView.isEditorPane
                                       ? activeView.document.fileName : title

    signal emptied(bool userInitiated)
    signal paneFinished(string paneId, bool userInitiated)
    signal sessionDirty()
    // A file to open in the editor, at `line` (and `column`) when above 0.
    signal openFile(string path, int line, int column)
    // A pane's own close button (an editor's): the window asks first.
    signal closePaneRequested(string paneId)
    // A link from a pane that isn't a web or mail link: the window asks first.
    signal confirmLink(string url)
    // The queue pane's Go to pane, Open and Open diff.
    signal queueGoToPane(string paneId)
    // From a pane's header: its lead ({pane}), or what it leads ({pane, root?,
    // item?}, see Automation's paneTags), at its pane or in the queue view.
    signal goToLed(var led)
    signal queueOpenWorkers(string title, var paneIds, var done)
    signal queueOpenDiff(string worktree, string base)
    // The queue pane's Plan work with an agent or Fix with an agent: a new agent pane.
    signal queueOpenAgent(string directory, var argv, string title)

    ListModel { id: panes }
    // Changes panes: {entryId, root, sourceKind, defaultBranch, followedPane, focusPath, focusLine, scope, closeWhenGone}
    ListModel { id: changePanes }
    // Editor panes: {entryId, path, line, column, term}
    ListModel { id: editorPanes }
    // Queue panes (the queue full width): {entryId, queueRoot}
    ListModel { id: queuePanesModel }

    // `sandbox`: {sandbox, sandboxNetwork, confine, trustWorkspace, env,
    // extraRo, extraRw, spawnToken}; what's missing follows
    // [sandbox]. `confine` is another sandboxed pane's sandboxScope: the new
    // pane gets exactly that workspace (TerminalView.sandboxConfine).
    // `hostsAtMost`: the hosts of the sandboxed pane whose program asked for
    // this one; it can reach no others.
    function addPane(paneId, cwd, command, argv, name, sandbox, sessionId) {
        sandbox = sandbox || {}
        const confine = sandbox.confine && sandbox.confine.root !== undefined ? Object.assign({}, sandbox.confine) : {}
        if (sandbox.hostsAtMost !== undefined) confine.hostsAtMost = sandbox.hostsAtMost
        panes.append({ entryId: paneId, startDirectory: cwd || "", startCommand: command || "",
                       startArgv: JSON.stringify(argv || []), startName: name || "",
                       startConfine: JSON.stringify(confine),
                       startSandbox: sandbox.sandbox !== undefined ? !!sandbox.sandbox : config.sandboxEnabled,
                       startSandboxNetwork: sandbox.sandboxNetwork !== undefined ? !!sandbox.sandboxNetwork
                                                                                 : config.sandboxAllowNetwork,
                       startSessionId: sessionId || "",
                       startTrust: !!sandbox.trustWorkspace,
                       startSpawnToken: sandbox.spawnToken || "",
                       startEnv: JSON.stringify(sandbox.env || []),
                       startExtraRo: JSON.stringify(sandbox.extraRo || []),
                       startExtraRw: JSON.stringify(sandbox.extraRw || []) })
    }

    // A changes pane on `root`. `opts`: {sourceKind, defaultBranch,
    // followedPane, focusPath, focusLine, scope, closeWhenGone}. closeWhenGone: the
    // pane closes once its folder is removed (a queue item's worktree, which
    // Accept, Retry and Drop remove), instead of saying so.
    function addChangesPane(paneId, root, opts) {
        opts = opts || {}
        changePanes.append({ entryId: paneId, root: root, sourceKind: opts.sourceKind || "uncommitted",
                             defaultBranch: opts.defaultBranch || "", followedPane: opts.followedPane || "",
                             focusPath: opts.focusPath || "",
                             focusLine: opts.focusLine === undefined ? -1 : opts.focusLine, scope: opts.scope === undefined ? -1 : opts.scope,
                             closeWhenGone: !!opts.closeWhenGone })
    }

    // Splits `target` with a changes pane beside it; false at the pane limit.
    function splitWithChanges(target, direction, newId, root, opts, focus) {
        if (agentView) return false
        if (!paneLayout.canSplitIn(tree, target, direction, grid.width, grid.height, gap)) return false
        addChangesPane(newId, root, opts)
        tree = paneLayout.split(tree, target, direction, newId)
        if (focus !== false) Qt.callLater(focusPane, newId)
        return true
    }

    // A built-in editor pane on `path`, at `line`:`column` when above 0.
    function addEditorPane(paneId, path, line, column, term) {
        editorPanes.append({ entryId: paneId, path: path, line: line || 0, column: column || 0, term: term || "" })
    }

    // Splits `target` with an editor beside it; false at the pane limit.
    function splitWithEditor(target, direction, newId, path, line, column, focus, term) {
        if (agentView) return false
        if (!paneLayout.canSplitIn(tree, target, direction, grid.width, grid.height, gap)) return false
        addEditorPane(newId, path, line, column, term)
        tree = paneLayout.split(tree, target, direction, newId)
        if (focus !== false) Qt.callLater(focusPane, newId)
        return true
    }

    // The editor panes of this tab.
    function editors() {
        const out = []
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && v.isEditorPane) out.push(v)
        }
        return out
    }

    // This tab's editors with unsaved edits, and the names of their files.
    function unsavedEditors() { return editors().filter(v => v.modified) }
    function unsavedFiles() {
        return unsavedEditors().map(v => v.document.fileName)
    }

    // The queue full width on `root` (any directory in the repository).
    function addQueuePane(paneId, root) {
        queuePanesModel.append({ entryId: paneId, queueRoot: root })
    }

    // The queue panes of this tab, for reuse.
    function queuePanes() {
        const out = []
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && v.isQueuePane) out.push(v)
        }
        return out
    }

    // The changes panes of this tab, for reuse.
    function changesPanes() {
        const out = []
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && v.isChangesPane) out.push(v)
        }
        return out
    }

    function openFind() {
        const v = views[activePane]
        if (v) v.openFind()
    }

    function focusPane(paneId) {
        const v = views[paneId]
        if (!v) return
        activePane = paneId
        if (!covered) v.forceActiveFocus()
    }
    function focusActivePane() { focusPane(activePane) }

    // Splits `target` ("row" = new pane to the right, "column" = below).
    // `sandbox` as for addPane; a sandboxed pane's splits stay sandboxed.
    function splitPane(target, direction, newId, cwd, argv, focus, sandbox) {
        if (agentView) return false
        if (!paneLayout.canSplitIn(tree, target, direction, grid.width, grid.height, gap)) return false
        const from = views[target]
        sandbox = Object.assign({}, sandbox || {})
        // inheritSandbox false (cortlandd's queue workers, Automation::
        // sandboxOptions): the pane's sandbox is its own, not its neighbour's.
        if (from && from.isTerminal && from.sandboxed && sandbox.inheritSandbox !== false) {
            sandbox.sandbox = true
            if (!from.sandboxAllowNetwork) sandbox.sandboxNetwork = false
            // Its workspace, not one worked out from its directory, which
            // the program inside sets (OSC 7).
            if (!sandbox.confine) sandbox.confine = from.sandboxScope
        }
        addPane(newId, cwd || (from ? from.workingDirectory : ""), "", argv, "", sandbox)
        tree = paneLayout.split(tree, target, direction, newId)
        if (focus !== false) Qt.callLater(focusPane, newId)
        return true
    }

    // Splits `target` with a pane attached to the running cortlandd session
    // `state` names (Main.qml's sessionPaneState); false at the pane limit.
    function splitWithSession(target, direction, newId, state) {
        if (agentView) return false
        if (!paneLayout.canSplitIn(tree, target, direction, grid.width, grid.height, gap)) return false
        addPane(newId, state.cwd, state.command, state.argv, state.name, state.sandbox, state.sessionId)
        tree = paneLayout.split(tree, target, direction, newId)
        return true
    }

    function split(direction, newId) { return splitPane(activePane, direction, newId, "", [], true) }

    function hasPane(paneId) { return paneLayout.panes(tree).indexOf(paneId) >= 0 }

    // The changes panes that go with pane `paneId` when Cortland closes it
    // with its tab (PaneLayout::closingWith): beside a queue worker, its
    // turn's diff, bound to a worktree Accept removes, would otherwise keep
    // the tab.
    function panesClosingWith(paneId) {
        const list = []
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (!v) continue
            const kind = v.isTerminal ? "terminal" : v.isChangesPane ? "changes" : v.isEditorPane ? "editor" : "queue"
            list.push({ id: id, kind: kind, followed: v.isChangesPane ? v.model.followedPane : "",
                        comments: v.isChangesPane ? v.model.commentCount : 0 })
        }
        return paneLayout.closingWith(paneId, list)
    }

    function removePane(paneId, userInitiated) {
        const closing = views[paneId]
        if (closing && closing.isTerminal) closing.closeSession()
        // By hand, and asked about: its unsaved edits aren't kept.
        if (closing && closing.isEditorPane && closing.modified && userInitiated) closing.document.discardUnsaved()
        for (let i = 0; i < panes.count; ++i) {
            if (panes.get(i).entryId === paneId) {
                panes.remove(i)
                break
            }
        }
        for (let i = 0; i < changePanes.count; ++i) {
            if (changePanes.get(i).entryId === paneId) {
                changePanes.remove(i)
                break
            }
        }
        for (let i = 0; i < editorPanes.count; ++i) {
            if (editorPanes.get(i).entryId === paneId) {
                editorPanes.remove(i)
                break
            }
        }
        for (let i = 0; i < queuePanesModel.count; ++i) {
            if (queuePanesModel.get(i).entryId === paneId) {
                queuePanesModel.remove(i)
                break
            }
        }
        const next = paneLayout.remove(tree, paneId)
        const ids = paneLayout.panes(tree)
        const fallback = paneLayout.cycle(tree, paneId, -1)
        setView(paneId, null)
        tree = next
        sessionDirty()
        if (paneLayout.count(next) === 0) {
            emptied(!!userInitiated)
            return
        }
        if (activePane === paneId) focusPane(fallback !== paneId ? fallback : paneLayout.panes(next)[0])
    }

    function moveFocus(direction) {
        const target = paneLayout.neighbor(tree, activePane, direction)
        if (target.length > 0) focusPane(target)
    }

    function cycleFocus(step) {
        focusPane(paneLayout.cycle(tree, activePane, step))
    }

    // The tab, or the window, is closing and the person chose not to save.
    function discardUnsaved() { for (const v of unsavedEditors()) v.document.discardUnsaved() }

    function closeAllSessions() {
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && v.isTerminal) v.closeSession()
        }
    }

    function closeIdleSessions() {
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && v.isTerminal && v.daemonBacked && !v.isBusySession())
                v.closeSession()
        }
    }

    function runningProcesses(skipDaemonBacked) {
        const out = []
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && v.hasRunningProcess() && !(skipDaemonBacked && v.isTerminal && v.daemonBacked))
                out.push(v.foregroundProcess())
        }
        return out
    }

    // The sessions quitting would leave running: {agents: [{paneId, state}], programs: [name]}.
    function runningSessions() {
        const out = { agents: [], programs: [] }
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (!v || !v.isTerminal || !v.daemonBacked || !v.isBusySession()) continue
            if (v.agentState !== "idle") out.agents.push({ paneId: id, state: v.agentState })
            else out.programs.push(v.foregroundProcess() || v.paneName || qsTr("a session"))
        }
        return out
    }

    // Changes and queue panes are not restored: they are left out of the saved tree.
    // Editors are, by the file they show.
    function sessionState() {
        const paneStates = {}
        let saved = tree
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && (v.isChangesPane || v.isQueuePane || (v.isEditorPane && v.filePath.length === 0))) {
                saved = paneLayout.remove(saved, id)
                continue
            }
            if (v && v.isEditorPane) {
                paneStates[id] = { editor: { path: v.filePath } }
                continue
            }
            paneStates[id] = { cwd: v ? v.workingDirectory : "" }
            if (v && v.daemonSessionId.length > 0) paneStates[id].sessionId = v.daemonSessionId
            if (v && v.paneName.length > 0) paneStates[id].name = v.paneName
            if (v && v.sandboxed) {
                paneStates[id].sandbox = { sandbox: true, sandboxNetwork: v.sandboxAllowNetwork }
                // Restored into the same workspace, whatever its directory says.
                if (v.sandboxScope.root !== undefined) paneStates[id].sandbox.confine = v.sandboxScope
            }
        }
        const ids = paneLayout.panes(saved)
        return { tree: saved, activePane: ids.indexOf(activePane) >= 0 ? activePane : (ids[0] || ""),
                 title: customTitle, panes: paneStates }
    }

    // The tab's layout for cortlandd (DaemonControlClient.setTabLayout): its
    // terminal panes and their sessions, other panes left out.
    function daemonLayout() {
        let saved = tree
        const sessions = {}
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && v.isTerminal && v.daemonSessionId.length > 0) sessions[id] = v.daemonSessionId
            else saved = paneLayout.remove(saved, id)
        }
        const ids = paneLayout.panes(saved)
        return { tree: saved, activePane: ids.indexOf(activePane) >= 0 ? activePane : (ids[0] || ""),
                 title: customTitle, sessions: sessions }
    }

    onCurrentChanged: if (current) Qt.callLater(focusOnShow)
    // Not from a dialog that came up as the tab did, such as a question about
    // one of its files: Enter would reach the pane behind it. Only one with
    // the keys counts, as a tooltip is in the overlay too.
    function focusOnShow() {
        for (let i = grid.Window.activeFocusItem; i; i = i.parent)
            if (i === grid.Overlay.overlay) return
        focusActivePane()
    }
    onTitleChanged: automation.tabTitleChanged(tabId, title, customTitle.length > 0)
    onCustomTitleChanged: automation.tabTitleChanged(tabId, title, customTitle.length > 0)
    onTabIdChanged: automation.tabTitleChanged(tabId, title, customTitle.length > 0)

    Repeater {
        model: panes
        delegate: TerminalView {
            id: view
            // Model fields are named so they don't shadow the view's own
            // properties (paneId, command, workingDirectory, argv).
            required property string entryId
            required property string startDirectory
            required property string startCommand
            required property string startArgv
            required property string startName
            required property bool startSandbox
            required property bool startSandboxNetwork
            required property string startConfine
            required property string startSessionId
            // A queue worker's: trusted workspace, environment, read-only paths
            // (Automation::sandboxOptions).
            required property bool startTrust
            required property string startSpawnToken
            required property string startEnv
            required property string startExtraRo
            required property string startExtraRw
            readonly property var rect: grid.rects[entryId] || ({ x: 0, y: 0, width: 0, height: 0 })
            readonly property bool isTerminal: true
            // A task's lead and workers, and every pane in a split tab, get a
            // one-line header: short id, name or task id, role, status.
            readonly property var tag: automation.paneTags[entryId] || null
            readonly property int headerHeight: tag ? Math.round(20 * config.sidebarTextScale) : 0

            x: rect.x
            y: rect.y + headerHeight
            width: rect.width
            height: Math.max(0, rect.height - headerHeight)
            visible: width > 0 && height > 0
            dimmed: paneLayout.count(grid.tree) > 1 && grid.activePane !== entryId
            paneId: entryId
            tabId: grid.tabId
            paneName: startName
            daemonSessionId: startSessionId
            keepHeadless: grid.agentView
            argv: JSON.parse(startArgv)
            sandboxed: startSandbox
            sandboxAllowNetwork: startSandboxNetwork
            sandboxConfine: JSON.parse(startConfine)
            sandboxAllowHostsOnly: config.sandboxHostsLimited
            sandboxAllowHosts: config.sandboxHosts
            sandboxExtraRw: config.sandboxExtraRw.concat(JSON.parse(startExtraRw))
            sandboxExtraRo: config.sandboxExtraRo.concat(JSON.parse(startExtraRo))
            sandboxTrustWorkspace: startTrust
            spawnToken: startSpawnToken
            environment: JSON.parse(startEnv)
            sandboxEnv: config.sandboxEnv
            sandboxProfiles: config.sandboxProfiles

            theme: appTheme
            workingDirectory: startDirectory
            command: startCommand
            fontFamily: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
            // The interface scale enlarges everything, so the terminal takes
            // it back out: its text stays the size [font] size says.
            fontSize: config.fontSize / config.uiScale
            padding: Math.round(config.padding / config.uiScale)
            boldIsBright: config.boldIsBright
            cursorShape: config.cursorShape
            cursorBlink: config.cursorBlink
            backgroundOpacity: config.opacity
            scrollbackLines: config.scrollbackLines
            clipboardWrite: config.clipboardWrite
            allowHyperlinks: config.allowHyperlinks
            scrollOnOutput: config.scrollOnOutput
            scrollOnKeystroke: config.scrollOnKeystroke
            mouseAutohide: config.mouseAutohide
            audibleBell: config.audibleBell
            shellProgram: config.shellProgram
            shellArgs: config.shellArgs
            shellIntegration: config.shellIntegration

            Component.onCompleted: {
                grid.setView(entryId, view)
                if (grid.activePane.length === 0) grid.activePane = entryId
                // The tab's active pane when the call runs: a restored tab sets
                // its saved one after its first pane is created.
                if (grid.current && grid.activePane === entryId) Qt.callLater(grid.focusActivePane)
            }
            onActiveFocusChanged: if (activeFocus) {
                grid.activePane = entryId
                // Visiting the pane is what acknowledges its failed command.
                automation.acknowledgeFailure(entryId)
            }
            // A shell pane closes when its shell exits. A worker pane (started
            // with a command), a restored/reopened pane, or one that exited
            // while detached or failed to attach stays open so its final output
            // and exited state can be seen; any key closes it.
            onDaemonSessionIdChanged: grid.sessionDirty()
            onFinished: if (!view.staysOpenOnExit) grid.paneFinished(entryId, false)
            readonly property bool isWorkerPane: startArgv !== "[]"
            readonly property bool staysOpenOnExit: isWorkerPane || reattachedExited || attachFailed || startSessionId.length > 0
            // Program output picks the link (an OSC 8 target can differ from
            // its text), so only web and mail links open without asking.
            onLinkActivated: (url) => {
                if (/^(https?|mailto):/i.test(url)) Qt.openUrlExternally(url)
                else grid.confirmLink(url)
            }
            onFileActivated: (path, line, column) => grid.openFile(path, line, column)

            Rectangle {
                visible: view.staysOpenOnExit && !view.running && !view.connecting
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.margins: 8
                width: exitedText.implicitWidth + 16
                height: exitedText.implicitHeight + 8
                radius: Math.min(4, appTheme.radius)
                color: appTheme.surface
                Text {
                    id: exitedText
                    anchors.centerIn: parent
                    text: qsTr("Process exited · press any key or click to close")
                    color: appTheme.foreground
                    font.pixelSize: 11
                }
                HoverHandler { cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: grid.paneFinished(entryId, true) }
            }
            // Another window owns this session's size (Step 4c): the pane
            // shows the PTY at that size, clipped, and says so here. The
            // badge sits in the strip below the rows drawn (the view keeps
            // one free while clipping), so it never covers terminal text.
            // Focusing the window or typing here makes this window the owner.
            Item {
                id: sizeBadgeStrip
                readonly property real gridBottom: view.padding + view.shownRows * view.cellHeight
                visible: view.sizeBadge.length > 0 && height >= sizeBadge.height + 2
                x: 0
                y: gridBottom
                width: parent.width
                height: Math.max(0, parent.height - gridBottom)
                Rectangle {
                    id: sizeBadge
                    anchors.right: parent.right
                    anchors.rightMargin: 6
                    anchors.top: parent.top
                    anchors.topMargin: 2
                    width: sizeBadgeText.implicitWidth + 12
                    height: Math.min(sizeBadgeText.implicitHeight + 6, Math.max(sizeBadgeText.implicitHeight, view.cellHeight))
                    radius: Math.min(4, appTheme.radius)
                    color: appTheme.surface
                    opacity: 0.92
                    Text {
                        id: sizeBadgeText
                        anchors.centerIn: parent
                        text: view.sizeBadge
                        color: appTheme.subtext0
                        font.pixelSize: 10
                        font.features: { "tnum": 1 }
                    }
                    HoverHandler { id: sizeBadgeHover }
                    ToolTip.visible: sizeBadgeHover.hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Another window set this terminal's size. Type here or focus this window to size it to this window.")
                }
            }
            Rectangle {
                visible: view.connecting
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.margins: 8
                width: connectingText.implicitWidth + 16
                height: connectingText.implicitHeight + 8
                radius: Math.min(4, appTheme.radius)
                color: appTheme.surface
                Text {
                    id: connectingText
                    anchors.centerIn: parent
                    text: qsTr("Connecting…")
                    color: appTheme.foreground
                    font.pixelSize: 11
                }
            }
            Keys.onPressed: (event) => {
                if (view.staysOpenOnExit && !view.running && !view.connecting) {
                    event.accepted = true
                    grid.paneFinished(entryId, true)
                }
            }

            Rectangle {
                id: header
                visible: view.headerHeight > 0
                y: -view.headerHeight
                width: parent.width
                height: view.headerHeight
                color: appTheme.mantle
                readonly property var tag: view.tag || ({})
                // What its agent is doing and for what, as its tab's tooltip
                // has it when it's alone there; not over a part with its own.
                readonly property string work: (automation.agentRows, automation.agentLines(entryId))
                HoverHandler { id: headerHover }
                ToolTip.visible: headerHover.hovered && work.length > 0 && !shortIdHover.hovered && !headerCloseHover.hovered
                ToolTip.delay: 600
                ToolTip.text: work
                readonly property color toneColor: {
                    const tone = tag.tone
                    if (tone === "attention") return appTheme.error
                    if (tone === "active") return appTheme.warning
                    if (tone === "waiting") return appTheme.palette(4)
                    if (tone === "good") return appTheme.success
                    if (tone === "bad") return appTheme.error
                    return appTheme.overlay0
                }
                // The avatar's pose: needs you first, then a failure, then a
                // lead waiting on busy workers (even while its own turn runs,
                // as it usually waits inside one), then its own work.
                readonly property string avatarPose: {
                    const st = view.agentState
                    if (view.running && st === "ready") return "ready"
                    if (tag.tone === "bad" || tag.failed) return "failed"
                    if (tag.lead && (tag.busyWorkers || 0) > 0) return "lead"
                    if (st === "working") return "working"
                    if (st === "done" || tag.tone === "good") return "done"
                    return "idle"
                }
                // Turning to needs you, done or failed pops the avatar, once
                // the pane has settled (a restored pane's first tags don't),
                // and only while the avatar may move.
                onAvatarPoseChanged: {
                    if (popArmed.armed && headerAvatar.visible && headerAvatar.moving)
                        header.playPop(header.avatarPose)
                }
                // The pop runs in the grid's overlay, not in this pane, so it
                // finishes even when the pane closes right after turning
                // green (a lead accepts a worker and closes it at once). It is
                // kept inside the pane's area as it was when the pop began.
                property bool popping: false
                property var popItem: null
                function playPop(p) {
                    if (p !== "ready" && p !== "done" && p !== "failed") return
                    if (popItem) { try { popItem.destroy() } catch (e) {} }
                    const area = view.mapToItem(popOverlay, 0, -view.headerHeight)
                    const at = headerAvatar.mapToItem(popOverlay, 0, 0)
                    popItem = avatarPopComponent.createObject(popOverlay, {
                        x: area.x, y: area.y,
                        width: view.width, height: view.height + view.headerHeight,
                        avatarX: at.x - area.x, avatarY: at.y - area.y,
                        smallSize: headerAvatar.width
                    })
                    popping = true
                    popDone.restart()
                    popItem.play(p)
                }
                Timer {
                    id: popDone
                    // Just under the pop's 1200 ms, so the header avatar is back as
                    // the pop shrinks onto it.
                    interval: 1190
                    onTriggered: { header.popping = false; header.popItem = null }
                }
                Timer {
                    id: popArmed
                    property bool armed: false
                    interval: 2000
                    running: true
                    onTriggered: armed = true
                }
                Row {
                    x: 8
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 6
                    width: parent.width - status.width - headerClose.width - 32
                    clip: true
                    // The header's height less 2 px above and below.
                    AgentAvatar {
                        id: headerAvatar
                        visible: config.agentAvatars
                        anchors.verticalCenter: parent.verticalCenter
                        width: view.headerHeight - 4
                        height: width
                        opacity: header.popping ? 0 : 1
                        pose: header.avatarPose
                        animate: header.visible && config.agentAvatars
                        // Clicking it replays the pop of a needs you, done or
                        // failed pane.
                        TapHandler { onTapped: header.playPop(header.avatarPose) }
                    }
                    // The pane's short id: what you and agents can call it
                    // ("look at #482"). Hovering shows the full id.
                    Text {
                        text: "#" + (header.tag.shortId || "")
                        color: appTheme.overlay0
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                        HoverHandler { id: shortIdHover }
                        ToolTip.visible: shortIdHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Pane id %1").arg(entryId)
                    }
                    Text {
                        visible: text.length > 0
                        text: header.tag.title || ""
                        color: grid.activePane === entryId ? appTheme.foreground : appTheme.subtext0
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        font.weight: Font.DemiBold
                        font.features: { "tnum": 1 }
                    }
                    Text {
                        objectName: "paneRole"
                        text: header.tag.role || ""
                        textFormat: Text.PlainText
                        color: appTheme.overlay0
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        elide: Text.ElideRight
                    }
                    // A queue worker's lead: a click goes to its pane.
                    Text {
                        objectName: "paneLedBy"
                        visible: (header.tag.ledByPane || "").length > 0
                        text: qsTr("led by %1").arg(header.tag.ledBy || "")
                        textFormat: Text.PlainText
                        color: ledByArea.containsMouse ? appTheme.accent : appTheme.overlay0
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        font.underline: ledByArea.containsMouse
                        // Not a TapHandler: the header's own would fire too
                        // and bring this pane back.
                        MouseArea {
                            id: ledByArea
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: grid.goToLed({ pane: header.tag.ledByPane })
                        }
                    }
                }
                // Closes the pane, asking first if it still runs something.
                Text {
                    id: headerClose
                    anchors.right: parent.right
                    anchors.rightMargin: 8
                    anchors.verticalCenter: parent.verticalCenter
                    text: "✕"
                    color: headerCloseHover.hovered ? appTheme.foreground : appTheme.overlay0
                    font.pixelSize: Math.round(11 * config.sidebarTextScale)
                    HoverHandler { id: headerCloseHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: grid.closePaneRequested(entryId) }
                    ToolTip.visible: headerCloseHover.hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Close Pane (Ctrl+Shift+Alt+W)")
                }
                Row {
                    id: status
                    objectName: "paneStatus"
                    visible: (header.tag.status || "").length > 0
                    anchors.right: headerClose.left
                    anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 5
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: "●"
                        color: header.toneColor
                        font.pixelSize: Math.round(8 * config.sidebarTextScale)
                    }
                    Text {
                        objectName: "paneStatusText"
                        text: header.tag.status || ""
                        textFormat: Text.PlainText
                        color: header.tag.tone === "quiet" && !statusArea.containsMouse ? appTheme.overlay0 : header.toneColor
                        font.pixelSize: Math.round(11 * config.sidebarTextScale)
                        font.underline: statusArea.containsMouse
                    }
                }
                // A lead's status opens what it leads that's in progress.
                MouseArea {
                    id: statusArea
                    objectName: "paneLeadsArea"
                    anchors.fill: status
                    visible: status.visible && (header.tag.leads || []).length > 0
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        // As they are now: the rows don't change under the pointer.
                        leadsMenu.leads = header.tag.leads
                        leadsMenu.popup(statusArea, 0, statusArea.height)
                    }
                }
                Menu {
                    id: leadsMenu
                    objectName: "paneLeadsMenu"
                    property var leads: []
                    width: Math.min(Math.round(360 * config.sidebarTextScale), grid.width)
                    background: Rectangle {
                        color: appTheme.surface
                        radius: Math.min(6, appTheme.radius)
                        border.color: appTheme.surface0
                    }
                    Repeater {
                        model: leadsMenu.leads
                        delegate: MenuItem {
                            required property var modelData
                            objectName: "paneLeadsItem"
                            id: ledRow
                            // The whole line, for a screen reader; "&" is a
                            // menu's mnemonic mark: doubled, it's itself.
                            text: (modelData.title + " \u00b7 " + modelData.state).replace(/&/g, "&&")
                            implicitHeight: Math.round(32 * config.sidebarTextScale)
                            // The title takes the room the state leaves.
                            contentItem: Item {
                                Text {
                                    objectName: "paneLeadsTitle"
                                    width: Math.min(implicitWidth, Math.max(0, parent.width - ledState.width))
                                    height: parent.height
                                    text: ledRow.modelData.title
                                    textFormat: Text.PlainText
                                    color: appTheme.foreground
                                    font.pixelSize: Math.round(13 * config.sidebarTextScale)
                                    verticalAlignment: Text.AlignVCenter
                                    elide: Text.ElideRight
                                    Text {
                                        id: ledState
                                        objectName: "paneLeadsState"
                                        x: parent.width
                                        width: Math.min(implicitWidth, ledRow.contentItem.width)
                                        height: parent.height
                                        text: " \u00b7 " + ledRow.modelData.state
                                        textFormat: Text.PlainText
                                        color: appTheme.subtext0
                                        font: parent.font
                                        verticalAlignment: Text.AlignVCenter
                                        elide: Text.ElideRight
                                    }
                                }
                            }
                            onTriggered: grid.goToLed(modelData)
                        }
                    }
                }
                Rectangle {
                    anchors.bottom: parent.bottom
                    width: parent.width
                    height: 1
                    color: appTheme.surface1
                    opacity: 0.6
                }
                TapHandler { onTapped: grid.focusPane(entryId) }
            }
            // A pane without a header, in a split tab, shows its close button
            // in the top-right corner while the pointer is over it (a pane
            // alone in its tab closes with the tab). The header has its own.
            HoverHandler { id: paneHover }
            Rectangle {
                id: cornerClose
                visible: !view.tag && paneLayout.count(grid.tree) > 1 && (paneHover.hovered || cornerCloseHover.hovered)
                         && !findBar.visible && view.notice.length === 0
                anchors.top: parent.top
                anchors.right: parent.right
                anchors.topMargin: 6
                anchors.rightMargin: 14
                width: Math.round(26 * config.sidebarTextScale)
                height: width
                radius: Math.min(5, appTheme.radius)
                color: cornerCloseHover.hovered ? appTheme.surface1 : appTheme.surface
                border.color: appTheme.surface1
                Text {
                    anchors.centerIn: parent
                    text: "✕"
                    color: appTheme.foreground
                    opacity: cornerCloseHover.hovered ? 1 : 0.75
                    font.pixelSize: Math.round(13 * config.sidebarTextScale)
                }
                HoverHandler { id: cornerCloseHover; cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: grid.closePaneRequested(entryId) }
                ToolTip.visible: cornerCloseHover.hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Close Pane (Ctrl+Shift+Alt+W)")
            }

            // A notice from Cortland about this pane (a stale hook helper).
            Rectangle {
                id: noticeBar
                visible: view.notice.length > 0
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: noticeText.implicitHeight + 12
                color: appTheme.surface
                Text {
                    id: noticeText
                    anchors.fill: parent
                    anchors.margins: 6
                    anchors.rightMargin: 28
                    text: view.notice
                    color: appTheme.foreground
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
                Text {
                    anchors.right: parent.right
                    anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    text: "×"
                    color: appTheme.foreground
                    TapHandler { onTapped: view.dismissNotice() }
                }
            }

            // A local server that just started in this pane, offered in the
            // notice's look: at the left, short of the corner's buttons, and
            // under a notice. MouseAreas, so that a click stays out of the
            // terminal below, which would take the keys.
            Rectangle {
                id: serverBar
                objectName: "serverBar"
                visible: view.serverUrl.length > 0
                anchors.left: parent.left
                anchors.top: noticeBar.visible ? noticeBar.bottom : parent.top
                readonly property real cornerWidth: sandboxBadge.visible ? sandboxBadge.width + sandboxBadge.anchors.rightMargin + 6
                                                  : noticeBar.visible || view.tag ? 0
                                                  : cornerClose.width + cornerClose.anchors.rightMargin + 6
                width: Math.min(Math.ceil(serverText.implicitWidth) + 34, Math.max(0, parent.width - cornerWidth))
                height: serverText.implicitHeight + 12
                color: appTheme.surface
                Text {
                    id: serverText
                    anchors.fill: parent
                    anchors.margins: 6
                    anchors.rightMargin: 28
                    text: qsTr("Open %1 in browser").arg(view.serverLabel)
                    textFormat: Text.PlainText
                    color: appTheme.foreground
                    font.pixelSize: 12
                    font.underline: serverOpen.containsMouse
                    elide: Text.ElideRight
                }
                MouseArea {
                    id: serverOpen
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        const url = view.serverUrl
                        view.dismissServer()
                        Qt.openUrlExternally(url)
                    }
                }
                Text {
                    anchors.right: parent.right
                    anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    text: "×"
                    color: appTheme.foreground
                }
                MouseArea {
                    objectName: "serverBarClose"
                    anchors.right: parent.right
                    width: 28
                    height: parent.height
                    cursorShape: Qt.PointingHandCursor
                    onClicked: view.dismissServer()
                }
            }

            // Which panes are isolated: a quiet pill in the corner, out of
            // the way of the find bar and the notice.
            Rectangle {
                id: sandboxBadge
                visible: view.sandboxed && !findBar.visible && view.notice.length === 0
                anchors.top: parent.top
                anchors.right: parent.right
                anchors.topMargin: 6
                // Beside the corner close button while it shows, not over it.
                anchors.rightMargin: cornerClose.visible ? cornerClose.anchors.rightMargin + cornerClose.width + 6 : 10
                width: sandboxText.implicitWidth + 14
                height: sandboxText.implicitHeight + 4
                radius: height / 2
                color: appTheme.mantle
                border.width: 1
                border.color: Qt.rgba(appTheme.accent.r, appTheme.accent.g, appTheme.accent.b, 0.45)
                opacity: grid.activePane === entryId ? 0.95 : 0.6
                Text {
                    id: sandboxText
                    objectName: "sandboxBadgeText"
                    anchors.centerIn: parent
                    text: (view.sandboxNetworkMode === "offline" ? qsTr("Sandboxed · offline")
                           : view.sandboxNetworkMode === "listed" ? qsTr("Sandboxed · listed hosts")
                                                                  : qsTr("Sandboxed · open network"))
                          + (view.refusedHosts.length > 0 ? qsTr(" · %1 refused").arg(view.refusedHosts.length) : "")
                    color: appTheme.accent
                    font.pixelSize: Math.round(10 * config.sidebarTextScale)
                    font.weight: Font.Medium
                }
                readonly property string about:
                    qsTr("Runs in a bwrap sandbox: read-write in %1, no access to the rest of your home.")
                        .arg(view.sandboxRoot.length > 0 ? view.sandboxRoot : qsTr("its workspace"))
                    + "\n" + (view.sandboxNetworkMode === "offline" ? qsTr("Network: offline.")
                              : view.sandboxNetworkMode !== "listed" ? qsTr("Network: open. It can reach any host, and this machine's localhost.")
                              : view.sandboxHosts.length === 0 ? qsTr("Network: no host, as allow_hosts is empty.")
                                                               : qsTr("Network: only %1.").arg(view.sandboxHosts.join(", ")))
                HoverHandler { id: sandboxHover }
                MouseArea {
                    objectName: "sandboxBadge"
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: sandboxInfo.opened ? sandboxInfo.close() : sandboxInfo.open()
                }
                ToolTip.visible: sandboxHover.hovered && !sandboxInfo.visible
                ToolTip.delay: 400
                ToolTip.text: about + (view.refusedHosts.length > 0 ? "\n" + qsTr("Click to see the hosts it was refused.") : "")

                // The same to stay open, with what the sandbox refused.
                Popup {
                    id: sandboxInfo
                    objectName: "sandboxInfo"
                    parent: sandboxBadge
                    x: sandboxBadge.width - width
                    y: sandboxBadge.height + 4
                    width: Math.min(460, view.width - 20)
                    height: Math.min(implicitHeight, view.height - 40)
                    padding: 12
                    focus: true  // for Escape; the terminal has it back after
                    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
                    background: Rectangle {
                        color: appTheme.mantle
                        radius: Math.min(6, appTheme.radius)
                        border.color: appTheme.surface0
                    }
                    contentItem: Flickable {
                        implicitHeight: sandboxInfoText.implicitHeight
                        contentHeight: sandboxInfoText.implicitHeight
                        clip: true
                        boundsBehavior: Flickable.StopAtBounds
                        Column {
                            id: sandboxInfoText
                            width: parent.width
                            spacing: 10
                            Text {
                                objectName: "sandboxAbout"
                                width: parent.width
                                wrapMode: Text.Wrap
                                textFormat: Text.PlainText
                                text: sandboxBadge.about
                                color: appTheme.foreground
                                font.pixelSize: 12
                            }
                            Text {
                                visible: view.refusedHosts.length > 0
                                text: qsTr("Hosts it was refused")
                                color: appTheme.accent
                                font.pixelSize: 12
                                font.weight: Font.DemiBold
                            }
                            RefusedHosts {
                                visible: hosts.length > 0
                                width: parent.width
                                hosts: view.refusedHosts
                                dropped: view.refusedDropped
                            }
                        }
                    }
                }
            }

            FindBar {
                id: findBar
                view: view
                visible: false
                anchors.top: parent.top
                anchors.right: parent.right
                anchors.margins: 8
                onClosed: grid.focusPane(entryId)
            }
            function openFind() { findBar.open() }

            // A thin scrollbar: shown while scrolled back, or when the pointer
            // reaches the right edge of a pane with scrollback. Drag the thumb
            // to scroll.
            Item {
                id: scrollStrip
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                width: 12
                readonly property bool hasScrollback: view.scrollSize > 0 && view.scrollSize < 1
                HoverHandler { id: stripHover }
                Rectangle {
                    id: thumb
                    visible: view.scrolledBack || thumbDrag.active || (stripHover.hovered && scrollStrip.hasScrollback)
                    anchors.right: parent.right
                    anchors.rightMargin: 3
                    width: stripHover.hovered || thumbDrag.active ? 7 : 4
                    radius: width / 2
                    color: appTheme.foreground
                    opacity: thumbDrag.active ? 0.6 : 0.35
                    y: view.scrollPosition * view.height
                    height: Math.max(24, view.scrollSize * view.height)
                    DragHandler {
                        id: thumbDrag
                        target: null
                        xAxis.enabled: false
                        property real startY: 0
                        onActiveChanged: if (active) startY = thumb.y
                        onTranslationChanged: {
                            if (!active) return
                            const track = Math.max(1, view.height - view.scrollSize * view.height)
                            const top = Math.max(0, Math.min(track, startY + translation.y))
                            view.scrollToFraction(top / track)
                        }
                    }
                }
            }
        }
    }

    Repeater {
        model: changePanes
        delegate: ChangesPane {
            id: changesView
            required property string entryId
            required property string root
            required property string sourceKind
            required property string defaultBranch
            required property string followedPane
            required property string focusPath
            required property int focusLine
            required property int scope
            required property bool closeWhenGone
            readonly property var rect: grid.rects[entryId] || ({ x: 0, y: 0, width: 0, height: 0 })
            x: rect.x
            y: rect.y
            width: rect.width
            height: rect.height
            visible: grid.current && width > 0 && height > 0
            dimmed: paneLayout.count(grid.tree) > 1 && grid.activePane !== entryId
            paneId: entryId
            Connections {
                target: changesView.model
                function onContentChanged() {
                    if (changesView.closeWhenGone && changesView.model.gone) changesView.closeRequested()
                }
            }

            Component.onCompleted: {
                model.sourceKind = sourceKind
                model.defaultBranch = defaultBranch
                model.tabPanes = paneLayout.panes(grid.tree)
                if (followedPane.length > 0) model.showTurn(followedPane, focusPath, focusLine, scope)
                else if (focusPath.length > 0) model.focusFile(focusPath, focusLine)
                model.repositoryRoot = root
                grid.setView(entryId, changesView)
                if (grid.activePane.length === 0) grid.activePane = entryId
                if (grid.current && grid.activePane === entryId) Qt.callLater(grid.focusActivePane)
            }
            onActiveFocusChanged: if (activeFocus) grid.activePane = entryId
            onOpenFile: (path) => grid.openFile(path, 0, 0)
            onCloseRequested: Qt.callLater(grid.removePane, entryId)
            Connections {
                target: grid
                function onTreeChanged() { changesView.model.tabPanes = paneLayout.panes(grid.tree) }
            }
        }
    }

    Repeater {
        model: editorPanes
        delegate: EditorPane {
            id: editorView
            required property string entryId
            required property string path
            required property int line
            required property int column
            required property string term
            readonly property var rect: grid.rects[entryId] || ({ x: 0, y: 0, width: 0, height: 0 })
            x: rect.x
            y: rect.y
            width: rect.width
            height: rect.height
            visible: grid.current && width > 0 && height > 0
            dimmed: paneLayout.count(grid.tree) > 1 && grid.activePane !== entryId
            paneId: entryId

            Component.onCompleted: {
                openPath(path, line, column)
                if (term.length > 0) document.searchTerm = term
                grid.setView(entryId, editorView)
                if (grid.activePane.length === 0) grid.activePane = entryId
                if (grid.current && grid.activePane === entryId) Qt.callLater(grid.focusActivePane)
            }
            onActiveFocusChanged: if (activeFocus) grid.activePane = entryId
            onCloseRequested: grid.closePaneRequested(entryId)
            onConfirmLink: (url) => grid.confirmLink(url)
        }
    }

    Repeater {
        model: queuePanesModel
        delegate: QueuePane {
            id: queueView
            required property string entryId
            required property string queueRoot
            root: queueRoot
            readonly property var rect: grid.rects[entryId] || ({ x: 0, y: 0, width: 0, height: 0 })
            x: rect.x
            y: rect.y
            width: rect.width
            height: rect.height
            visible: grid.current && width > 0 && height > 0
            dimmed: paneLayout.count(grid.tree) > 1 && grid.activePane !== entryId
            paneId: entryId
            Component.onCompleted: {
                grid.setView(entryId, queueView)
                if (grid.activePane.length === 0) grid.activePane = entryId
                if (grid.current && grid.activePane === entryId) Qt.callLater(grid.focusActivePane)
            }
            onActiveFocusChanged: if (activeFocus) grid.activePane = entryId
            onOpenFile: (path) => grid.openFile(path, 0, 0)
            onGoToPane: (id) => grid.queueGoToPane(id)
            onOpenWorkers: (title, paneIds, done) => grid.queueOpenWorkers(title, paneIds, done)
            onOpenDiff: (worktree, base) => grid.queueOpenDiff(worktree, base)
            onOpenAgent: (directory, argv, title) => grid.queueOpenAgent(directory, argv, title)
            onCloseRequested: Qt.callLater(grid.removePane, entryId)
        }
    }

    // Dividers between panes: a hairline, with a wider grab area for dragging.
    // The model is the count, not the list: the list is rebuilt on every
    // resize, and a list model would recreate the delegates, destroying the
    // MouseArea mid-drag. Delegates read their divider by index instead.
    Repeater {
        model: grid.dividerList.length
        delegate: Item {
            required property int index
            readonly property var modelData: grid.dividerList[index] || ({ x: 0, y: 0, width: 0, height: 0,
                                                                            vertical: false, parentStart: 0,
                                                                            parentExtent: 0, path: [], index: 0 })
            x: modelData.x
            y: modelData.y
            width: modelData.width
            height: modelData.height

            Rectangle {
                anchors.fill: parent
                color: appTheme.muted
            }
            MouseArea {
                anchors.centerIn: parent
                width: modelData.vertical ? 9 : parent.width
                height: modelData.vertical ? parent.height : 9
                cursorShape: modelData.vertical ? Qt.SplitHCursor : Qt.SplitVCursor
                preventStealing: true
                onPositionChanged: (mouse) => {
                    if (!pressed || !(modelData.parentExtent > 0)) return
                    const p = mapToItem(grid, mouse.x, mouse.y)
                    const along = modelData.vertical ? p.x : p.y
                    const fraction = (along - modelData.parentStart) / modelData.parentExtent
                    grid.tree = paneLayout.resize(grid.tree, modelData.path, modelData.index, fraction)
                }
            }
        }
    }

    // Avatar pops (see the pane header's playPop): each over its pane's area,
    // above the panes and dividers, taking no input. Each removes itself when
    // it ends.
    Item {
        id: popOverlay
        anchors.fill: parent
        z: 50
    }
    Component {
        id: avatarPopComponent
        Item {
            id: popArea
            property real avatarX: 0
            property real avatarY: 0
            property alias smallSize: avatarPop.smallSize
            function play(p) { avatarPop.play(p) }
            clip: true
            AgentAvatarPop {
                id: avatarPop
                x: popArea.avatarX
                y: popArea.avatarY
                bigSize: Math.round(64 * config.sidebarTextScale)
                fontPixelSize: Math.round(12 * config.sidebarTextScale)
                onRunningChanged: if (!running) popArea.destroy()
            }
        }
    }
}
