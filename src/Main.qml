import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Cortland

ApplicationWindow {
    id: win
    width: 1100
    height: 700
    minimumWidth: 400
    minimumHeight: 240
    visible: true
    title: {
        const base = remoteHelper.isRemote ? ("Cortland — " + remoteHelper.hostName) : "Cortland"
        return currentGrid && currentGrid.title.length > 0 ? currentGrid.title + " - " + base : base
    }
    // Transparent only when the config asks for translucency, so Hyprland's
    // own opacity rules aren't doubled by default.
    color: config.opacity < 1 ? "transparent" : appTheme.background

    Material.theme: appTheme.dark ? Material.Dark : Material.Light
    Material.accent: appTheme.accent
    // Dialogs and menus in the theme's own colors, not Material's grey.
    Material.background: appTheme.surface
    Material.foreground: appTheme.foreground
    Material.roundedScale: appTheme.radius

    // Tab state handed to a PaneGrid when its delegate is created.
    property var pendingTabs: ({})
    property bool closingConfirmed: false
    property string reopenNotice: ""
    property bool reopenNoticePersistent: false
    property bool legacyDaemonDetected: false
    property int reopenedSessionCount: 0
    property bool sidebarVisible: false
    property string sidebarPanel: "agents"
    // The width chosen by a drag, here or in an earlier window: read as this
    // window opens (windowstate.h). Too narrow a window shows less of it.
    property real sidebarWidth: windowState.sidebarWidth()
    readonly property real sidebarMaxWidth: Math.max(180, Math.min(600, width - rail.width - 240))
    readonly property real sidebarShownWidth: Math.min(sidebarWidth, sidebarMaxWidth)

    // The rail and Ctrl+Shift+<panel>: a new panel opens; the panel already
    // showing toggles the sidebar.
    function railClicked(id) {
        if (sidebarPanel === id) sidebarVisible = !sidebarVisible
        else { sidebarPanel = id; sidebarVisible = true }
    }
    // The queue's panel only while [queue] enabled is on.
    onSidebarPanelChanged: if (sidebarPanel === "queue" && !config.queueEnabled) sidebarPanel = "agents"
    Connections {
        target: config
        function onChanged() { if (win.sidebarPanel === "queue" && !config.queueEnabled) win.sidebarPanel = "agents" }
    }
    function togglePanel(id) {
        if (sidebarVisible && sidebarPanel === id) sidebarVisible = false
        else { sidebarPanel = id; sidebarVisible = true }
    }

    // Per-tab facts for the strip: title, agent state, the active pane's last
    // command, unsaved edits in any of its editors, and whether the active
    // pane is in a linked worktree.
    readonly property var tabsInfo: {
        automation.agentRows
        win.tabOrder
        const out = []
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            const v = g ? g.activeView : null
            out.push({
                title: g ? g.tabTitle : "",
                state: g ? automation.tabState(g.tabId) : "idle",
                failed: v ? automation.lastCommandFailed(g.activePane) : false,
                lastCommand: v ? automation.lastCommandSummary(g.activePane) : "",
                work: g ? automation.agentLines(g.activePane) : "",
                unsaved: g ? g.unsavedEditors().length > 0 : false,
                worktree: v ? v.inWorktree : false,
                // A tab with one pane shows that pane's short id; a split
                // tab's panes show theirs in their headers.
                shortId: g && paneLayout.count(g.tree) === 1 ? (automation.shortIds[g.activePane] || "") : ""
            })
        }
        return out
    }
    // The strip's order, for the Agents panel's tie-breaks.
    Binding {
        target: automation
        property: "tabOrder"
        value: {
            win.tabOrder
            const ids = []
            for (let i = 0; i < grids.count; ++i) {
                const g = grids.itemAt(i)
                if (g) ids.push(g.tabId)
            }
            return ids
        }
    }
    readonly property var currentGrid: (win.tabOrder, grids.count > 0 ? grids.itemAt(stack.currentIndex) : null)
    // Re-read whenever agent states change (agentRows notifies on that).
    readonly property var tabStates: {
        automation.agentRows
        win.tabOrder
        const out = []
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            out.push(g ? automation.tabState(g.tabId) : "idle")
        }
        return out
    }
    readonly property var tabTitles: {
        win.tabOrder
        const out = []
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            out.push(g ? g.title : "")
        }
        return out
    }

    ListModel { id: tabs }

    // Every pane id in the window, open or about to open, so a new pane's
    // short id ("#482") is one no other pane has.
    function allPaneIds() {
        const taken = []
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            if (g) taken.push(...paneLayout.panes(g.tree))
        }
        for (const id in pendingTabs) {
            const state = pendingTabs[id]
            if (state && state.tree) taken.push(...paneLayout.panes(state.tree))
        }
        return taken
    }

    function newPaneId() {
        return paneLayout.newPaneId(allPaneIds())
    }

    // "~" is expanded by the pane when it starts the shell.
    function expandHome(path) { return path }

    // Opens a tab. `state` is a saved tab ({tree, panes, activePane, title})
    // or empty for a fresh one running `command` in `cwd`; `sandbox`
    // ({sandbox, sandboxNetwork}) overrides [sandbox] for the fresh one.
    function openTab(state, cwd, command, select, sandbox) {
        const tabId = state && state.presetTabId ? state.presetTabId : paneLayout.newId()
        if (!state || !state.tree) {
            const paneId = newPaneId()
            const panes = {}
            panes[paneId] = { cwd: cwd || "", command: command || "", sandbox: sandbox }
            state = { tree: paneLayout.leaf(paneId), activePane: paneId, title: "", panes: panes }
        }
        pendingTabs[tabId] = state
        if (select === false) {
            tabs.append({ entryTabId: tabId })
        } else {
            // Next to the current tab, as on the Mac, and selected.
            const at = tabs.count === 0 ? 0 : stack.currentIndex + 1
            tabs.insert(at, { entryTabId: tabId })
            tabOrder++
            stack.currentIndex = at
            leaveProof()
        }
    }

    // A fresh tab in place of the last one, which closed on its own: nobody
    // went to it, so a proof card over the tabs stays.
    function openFallbackTab() {
        openTab(null, expandHome(config.defaultCwd), "", false)
        tabOrder++
        stack.currentIndex = 0
    }

    // The proof card covers the tabs, so going to a tab or a pane closes it
    // and gives the pane showing the keys. Only for going somewhere: tabs
    // opened, closed or moved in the background leave the card up.
    function leaveProof() {
        if (!proofCard.shown) return
        proofCard.close()
        focusShown()
    }
    // The keys to what the main area shows: the proof card, or the tab's pane.
    function focusShown() {
        if (proofCard.shown) proofCardView.forceActiveFocus()
        else if (currentGrid) currentGrid.focusActivePane()
    }
    // Keyboard moves and splits within the tab showing.
    function movePaneFocus(direction) {
        leaveProof()
        if (currentGrid) currentGrid.moveFocus(direction)
    }
    function cyclePaneFocus(step) {
        leaveProof()
        if (currentGrid) currentGrid.cycleFocus(step)
    }
    function splitCurrent(direction, sandbox) {
        if (!currentGrid) return
        leaveProof()
        currentGrid.splitPane(currentGrid.activePane, direction, newPaneId(), "", [], true, sandbox)
    }
    function findInPane() {
        leaveProof()
        if (currentGrid) currentGrid.openFind()
    }

    // `sandbox` as for openTab.
    function newTab(sandbox) {
        const view = currentGrid && currentGrid.activeView ? currentGrid.activeView : null
        const from = view ? view.workingDirectory : ""
        // From a sandboxed pane, a sandboxed tab keeps its workspace: the
        // directory is whatever the program inside last reported (OSC 7).
        if (view && view.isTerminal && view.sandboxed && view.sandboxScope.root !== undefined)
            sandbox = Object.assign({ confine: view.sandboxScope }, sandbox || {})
        openTab(null, from || expandHome(config.defaultCwd), "", undefined, sandbox)
    }

    // Bumped when tabs are reordered, so bindings that walk the tabs by
    // index (titles, states) re-read them: a move doesn't change the count.
    property int tabOrder: 0

    // Moves a tab, keeping its terminals, and keeps the same tab selected.
    function moveTab(from, to) {
        if (from === to || from < 0 || to < 0 || from >= tabs.count || to >= tabs.count) return
        const selected = tabs.get(stack.currentIndex).entryTabId
        tabs.move(from, to, 1)
        tabOrder++
        for (let i = 0; i < tabs.count; ++i)
            if (tabs.get(i).entryTabId === selected) stack.currentIndex = i
    }

    // Goes to a tab, also when it's the current one behind the proof card.
    function selectTab(i) {
        if (i < 0 || i >= tabs.count) return
        stack.currentIndex = i
        leaveProof()
    }

    function removeTab(i, userInitiated) {
        if (i < 0 || i >= tabs.count) return
        // The agent view's tab detaches; its worker runs on, headless.
        if (agentViewTabId.length > 0 && tabs.get(i).entryTabId === agentViewTabId) {
            closeAgentView()
            return
        }
        // Its agents' spending goes in the cost history before it's gone
        // (the last tab's at quit, which follows).
        const closing = grids.itemAt(i)
        // The tab showing stays shown, by identity, when another closes (a
        // queue worker's, closed by cortlandd after Accept in the background):
        // only closing the tab showing falls back to its neighbour.
        const shown = i === stack.currentIndex ? "" : tabs.get(stack.currentIndex).entryTabId
        const focused = shown.length > 0 ? win.activeFocusItem : null
        if (closing && win.recordsCosts && tabs.count > 1) automation.recordTabCosts(closing.tabId)
        if (closing) {
            if (userInitiated) closing.discardUnsaved()
            closing.closeAllSessions()
            daemonControl.forgetTabLayout(closing.tabId)
        }
        tabs.remove(i)
        if (tabs.count === 0) {
            if (userInitiated) {
                saveSession()
                Qt.quit()
                return
            }
            // Never quit silently when the last tab closed on its own:
            // keep a fresh tab open instead.
            openFallbackTab()
            return
        }
        const back = shown.length > 0 ? tabIndexOf(shown) : -1
        stack.currentIndex = back >= 0 ? back : Math.min(i, tabs.count - 1)
        // The keys stay where they were (the full Queue's Open PR, a pane).
        if (back >= 0 && focused && focused.activeFocus === false) focused.forceActiveFocus()
    }

    // Asks first when closing would interrupt something running, or lose
    // an editor's unsaved edits (asked whatever confirm_close says), which it
    // offers to save. `message` names the processes (%1); `unsavedMessage` the
    // files when nothing is running. `unsavedEditors()`: the editors with
    // edits in what's closing. `lead`: what to say instead of `message` when a
    // lead is closing ({title, text}, Automation.closingLeads, and `question`,
    // the unsaved dialog's first words); without a title, there's none.
    function confirmThen(processes, message, action, unsavedEditors, unsavedMessage, lead) {
        const files = unsavedEditors().map(v => v.document.fileName).join(", ")
        const leads = config.confirmClose && lead && lead.title ? lead : null
        const running = config.confirmClose && processes.length > 0 || leads !== null
        if (!running && files.length === 0) {
            action()
            return
        }
        saveBeforeClose.stop()
        if (files.length === 0) {
            confirm.title = leads ? leads.title : qsTr("Still running")
            confirm.message = leads ? leads.text : message.arg(processes.join(", "))
            confirm.action = action
            confirm.open()
            return
        }
        unsavedDialog.message = running
            ? (leads ? leads.question + " " + leads.text : message.arg(processes.join(", "))) + " " + qsTr("Unsaved changes to %1 will be lost.").arg(files)
            : unsavedMessage.arg(files)
        unsavedDialog.unsavedEditors = unsavedEditors
        unsavedDialog.action = action
        unsavedDialog.open()
    }
    // The save a close waits for. A question or an error is shown over the
    // file it's about.
    SaveBeforeClose {
        id: saveBeforeClose
        onAttention: (editor) => win.focusPaneAnywhere(editor.paneId)
    }
    // Asks before `action`, always.
    function askThen(title, message, action) {
        confirm.title = title
        confirm.message = message
        confirm.action = action
        confirm.open()
    }

    function tabIndexOf(tabId) {
        for (let i = 0; i < tabs.count; ++i)
            if (tabs.get(i).entryTabId === tabId) return i
        return -1
    }

    function closeTab(i) {
        const g = grids.itemAt(i)
        if (!g) return
        if (g.agentView) {
            closeAgentView()
            return
        }
        // The tab by id: while the dialog is up, tabs can be moved or closed,
        // and the index would then name another tab.
        const tabId = g.tabId
        const unsaved = () => { const at = tabIndexOf(tabId); return at >= 0 ? grids.itemAt(at).unsavedEditors() : [] }
        confirmThen(g.runningProcesses(), qsTr("Close this tab? It is still running %1."),
                    () => { const at = tabIndexOf(tabId); if (at >= 0) removeTab(at, true) },
                    unsaved, qsTr("Close this tab? Unsaved changes to %1 will be lost."),
                    Object.assign({ question: qsTr("Close this tab?") }, automation.closingLeads(paneLayout.panes(g.tree), true)))
    }

    function closePane() {
        const g = currentGrid
        if (g) closePaneIn(g, g.activePane)
    }

    function closePaneIn(g, id) {
        const v = g.views[id]
        if (!v) return
        // The agent view's pane detaches; its worker runs on, headless.
        if (g.agentView) {
            closeAgentView()
            return
        }
        // Looked up again when it closes: a save can take a while, and the
        // pane or its tab be gone by then.
        const tabId = g.tabId
        const grid = () => { const at = tabIndexOf(tabId); return at >= 0 ? grids.itemAt(at) : null }
        const unsaved = () => { const at = grid(); return at ? at.unsavedEditors().filter(e => e.paneId === id) : [] }
        confirmThen(v.hasRunningProcess() ? [v.foregroundProcess()] : [],
                    qsTr("Close this pane? It is still running %1."), () => { const at = grid(); if (at && at.hasPane(id)) at.removePane(id, true) },
                    unsaved, qsTr("Close this pane? Unsaved changes to %1 will be lost."),
                    Object.assign({ question: qsTr("Close this pane?") }, automation.closingLeads([id], false)))
    }

    function sessionState() {
        const out = []
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            // The agent view's session isn't a tab's: it stays headless.
            if (!g || g.agentView) continue
            // A tab holding only changes panes saves nothing.
            const state = g.sessionState()
            if (paneLayout.count(state.tree) > 0) out.push(state)
        }
        return { tabs: out, activeTab: stack.currentIndex }
    }

    Timer {
        id: sessionSaveTimer
        interval: 100
        onTriggered: win.saveSession()
    }

    function scheduleSaveSession() {
        sessionSaveTimer.restart()
    }

    // Every tab's split layout goes to cortlandd, so sessions that shared a
    // tab reopen in one tab wherever they reopen: with restore_session off,
    // in a remote window, or in a window attached alongside.
    Timer {
        id: tabLayoutTimer
        interval: 300
        onTriggered: win.pushTabLayouts()
    }

    function scheduleTabLayouts() {
        tabLayoutTimer.restart()
    }

    function pushTabLayouts() {
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            if (g && !g.agentView && g.tabId.length > 0) daemonControl.setTabLayout(g.tabId, g.daemonLayout())
        }
    }

    // For quitting: the quit dialog has asked, so this doesn't.
    function stopAllSessions() {
        session.stopAllDaemonSessions()
    }

    // The command palette's End All Sessions: asks first, and says why when
    // there's nothing to end or it couldn't.
    function askEndAllSessions() {
        const count = session.runningDaemonSessionCount()
        if (count > 0) {
            endSessionsDialog.count = count
            endSessionsDialog.open()
        } else {
            sayEndAllSessions(count < 0 ? "unreachable" : "none")
        }
    }

    function endAllSessions() {
        const result = session.endAllDaemonSessions()
        if (result === "ended") closeEndedPanes()
        else sayEndAllSessions(result)
    }

    function sayEndAllSessions(result) {
        alertDialog.title = qsTr("End All Sessions")
        alertDialog.text = result === "none" ? qsTr("No sessions are running in cortlandd.")
            : result === "unreachable" ? qsTr("Cortland couldn't reach cortlandd, so nothing was stopped.")
            : qsTr("cortlandd didn't answer, so sessions may still be running.")
        alertDialog.open()
    }

    // After cortlandd ended every session: closes the panes that showed one
    // (cortlandd doesn't tell them it's gone). Editors, changes and the queue
    // stay, as do panes whose process had already exited, kept open for their
    // final output, and shells running outside cortlandd.
    function closeEndedPanes() {
        const ended = []
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            if (!g) continue
            for (const id of paneLayout.panes(g.tree)) {
                const v = g.views[id]
                if (v && v.isTerminal && v.daemonBacked && (v.running || v.connecting))
                    ended.push({ tabId: g.tabId, paneId: id })
            }
        }
        // By id: closing a tab's last pane closes the tab, moving the others,
        // and the window's last tab is replaced by a fresh one.
        for (const e of ended) {
            const at = tabIndexOf(e.tabId)
            if (at >= 0) grids.itemAt(at).removePane(e.paneId, false)
        }
        focusShown()
    }

    function closeIdleSessions() {
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            if (g && !g.agentView) g.closeIdleSessions()
        }
    }

    function saveSession() {
        if (remoteHelper.isRemote) return
        if (config.restoreSession && (!launch.scripted || launch.sessionTest)) session.save(sessionState())
    }

    // Restores saved tabs and returns the list of daemon session ids they claim.
    function restoreSession() {
        const saved = session.load()
        if (!saved.tabs || saved.tabs.length === 0) return []
        const claimed = []
        for (const tab of saved.tabs) {
            const panes = tab.panes || {}
            for (const id in panes) {
                const sid = panes[id] && panes[id].sessionId ? panes[id].sessionId : ""
                if (sid.length > 0) claimed.push(sid)
            }
            openTab(tab, "", "", false)
        }
        selectTab(Math.min(saved.activeTab || 0, tabs.count - 1))
        return claimed
    }

    // Reopens every unattached cortlandd session (live or exited, bare shell
    // or not); never auto-kills orphan sessions. Sessions that shared a tab
    // come back in one tab with its split layout when the daemon kept it,
    // every other one in a tab of its own. A window attached alongside others
    // also opens the sessions they have attached.
    function reopenOrphanSessions(claimedSessionIds) {
        const res = session.reconcileOrphanSessions(claimedSessionIds || [], "", daemonControl.attachedAlongside,
                                                    allPaneIds())
        const list = res.sessions || []
        if (list.length === 0) return 0
        const hadTabs = tabs.count > 0
        for (const t of (res.tabs || [])) {
            const panes = {}
            for (const id in t.panes) panes[id] = sessionPaneState(t.panes[id])
            openTab({ tree: t.tree, activePane: t.activePane, title: t.title || "", panes: panes }, "", "", false)
        }
        if (!hadTabs && tabs.count > 0) selectTab(0)
        win.reopenedSessionCount = list.length
        win.reopenNotice = res.notice || ""
        return list.length
    }

    // A pane's saved state for a cortlandd session descriptor (as
    // reconcileOrphanSessions returns), attaching to the running session.
    function sessionPaneState(s) {
        return {
            cwd: s.cwd || "",
            command: s.command || "",
            argv: s.argv || [],
            name: s.name || "",
            sandbox: s.sandbox,
            sessionId: s.sessionId || ""
        }
    }

    // Opens one cortlandd session descriptor in a tab of its own.
    function openSessionTab(s, taken, select, presetTabId) {
        let paneId = s.paneId || ""
        if (paneId.length === 0 || taken.indexOf(paneId) >= 0)
            paneId = paneLayout.newPaneId(taken)
        taken.push(paneId)
        const panes = {}
        panes[paneId] = sessionPaneState(s)
        const tabState = {
            tree: paneLayout.leaf(paneId),
            activePane: paneId,
            title: s.title || "",
            panes: panes,
            presetTabId: presetTabId || ""
        }
        openTab(tabState, "", "", select)
    }

    // Step 4c (decision 5): a session another window opened is listed in
    // the Agents view and opens here only on request.
    function openElsewhereSession(sessionId) {
        const s = multiWindow.takeOpenedElsewhere(sessionId)
        if (!s.sessionId) return
        openSessionTab(s, allPaneIds(), true)
    }

    // An Agents inbox row with no pane (task spawn --headless): keeps the
    // running session in a tab of its own, an ordinary pane from then on.
    // From the agent view, that view gives way to the tab.
    function openHeadlessSession(paneId) {
        const s = automation.headlessDescriptor(paneId)
        if (!s.sessionId) return
        if (automation.agentViewPane === paneId) closeAgentView(true)
        s.title = workerTitle(paneId, s)
        // Its own id stays its own: the closing view's pane doesn't take it.
        openSessionTab(s, allPaneIds().filter(id => id !== paneId), true)
        scheduleSaveSession()
    }

    // The queue's Open: an item's worker and reviewer (`paneIds`, the worker
    // first) side by side in a tab. One already in a tab stays there, and one
    // with no pane joins it, attaching to its running session; with neither in
    // a tab they get one of their own, "Queue · <title>". False when none
    // could be opened here (another window has them, or they just ended).
    function openQueueWorkers(title, paneIds) {
        if (paneIds.indexOf(automation.agentViewPane) >= 0) closeAgentView(true)
        let beside = paneIds.find(id => gridIndexFor(id) >= 0) || ""
        for (const id of paneIds) {
            if (gridIndexFor(id) >= 0) continue
            const s = automation.headlessDescriptor(id)
            if (!s.sessionId) continue
            const g = beside ? grids.itemAt(gridIndexFor(beside)) : null
            // Side by side, or one below the other where that doesn't fit.
            if (!g || !["row", "column"].some(d => g.splitWithSession(beside, d, id, sessionPaneState(s)))) {
                s.title = qsTr("Queue \u00b7 %1").arg(title).slice(0, 80)
                // Its own id stays its own: a closing agent view's pane doesn't take it.
                openSessionTab(s, allPaneIds().filter(p => p !== id), true)
            }
            beside = beside || id
            scheduleSaveSession()
        }
        const first = paneIds.find(id => gridIndexFor(id) >= 0)
        if (!first) return false
        focusPaneAnywhere(first)
        return true
    }

    // A headless worker's tab title: its inbox row's ("t5vzc.1 impl"),
    // else its own name, else the session's title.
    function workerTitle(paneId, s) {
        const row = automation.inboxModel.get(automation.inboxModel.indexOf(paneId))
        return row.title || s.label || s.name || s.title || ""
    }

    // The agent view: a headless worker shown at full size in a tab of its
    // own, a real terminal attached to its session, until you leave it
    // (another tab or inbox row, Close, or Esc in the inbox). Then it
    // detaches and the worker goes on with no pane, still in the inbox and
    // not reopened at launch. "Keep as tab" makes it an ordinary tab. One
    // at a time.
    property string agentViewTabId: ""
    property string agentViewLabel: ""
    // The tab to go back to when the view is closed while showing.
    property string agentViewReturnTab: ""
    function showAgentView(paneId) {
        if (agentViewTabId.length > 0 && automation.agentViewPane === paneId) {
            const at = tabIndexOf(agentViewTabId)
            if (at >= 0) {
                selectTab(at)
                grids.itemAt(at).focusActivePane()
                return
            }
        }
        const s = automation.headlessDescriptor(paneId)
        if (!s.sessionId) return
        const back = agentViewTabId.length > 0 ? agentViewReturnTab
                                               : (currentGrid ? currentGrid.tabId : "")
        closeAgentView(true)
        agentViewReturnTab = back
        s.title = workerTitle(paneId, s)
        agentViewLabel = s.title
        automation.agentViewPane = paneId
        agentViewTabId = paneLayout.newId()
        openSessionTab(s, allPaneIds().filter(id => id !== paneId), true, agentViewTabId)
    }
    // `keepFocus`: leave the keys where they are (Esc in the inbox), rather
    // than in the tab shown in its place.
    function closeAgentView(keepFocus) {
        if (agentViewTabId.length === 0) return
        const at = tabIndexOf(agentViewTabId)
        const showing = at >= 0 && at === stack.currentIndex
        const g = grids.itemAt(stack.currentIndex)
        const keep = showing ? agentViewReturnTab : (g ? g.tabId : "")
        agentViewTabId = ""
        agentViewReturnTab = ""
        automation.agentViewPane = ""
        if (at < 0) return
        // No closeAllSessions: removing the tab only detaches its pane.
        tabs.remove(at)
        tabOrder++
        if (tabs.count === 0) {
            openFallbackTab()
            return
        }
        const back = tabIndexOf(keep)
        stack.currentIndex = back >= 0 ? back : Math.min(at, tabs.count - 1)
        const now = grids.itemAt(stack.currentIndex)
        if (showing && now && !keepFocus) Qt.callLater(now.focusActivePane)
    }
    // Leaving the agent view's tab for another closes the view.
    Connections {
        target: stack
        function onCurrentIndexChanged() {
            if (win.agentViewTabId.length === 0) return
            const g = grids.itemAt(stack.currentIndex)
            if (g && g.tabId === win.agentViewTabId) return
            Qt.callLater(win.leaveAgentView)
        }
    }
    function leaveAgentView() {
        if (agentViewTabId.length === 0) return
        const g = grids.itemAt(stack.currentIndex)
        if (g && g.tabId === agentViewTabId) return
        closeAgentView()
    }

    function allClaimedSessionIds() {
        const claimed = []
        const st = sessionState()
        for (const tab of (st.tabs || [])) {
            const panes = tab.panes || {}
            for (const id in panes) {
                const sid = panes[id] && panes[id].sessionId ? panes[id].sessionId : ""
                if (sid.length > 0) claimed.push(sid)
            }
        }
        return claimed
    }

    function openInitialSessions() {
        const explicitFresh = launch.command.length > 0 || launch.directory.length > 0
        const skipRestore = remoteHelper.isRemote || explicitFresh || (launch.scripted && !launch.sessionTest)
        const claimed = (!skipRestore && config.restoreSession) ? restoreSession() : []
        if (explicitFresh)
            openTab(null, launch.directory.length > 0 ? launch.directory : expandHome(config.defaultCwd), launch.command)
        if (!win.legacyDaemonDetected)
            reopenOrphanSessions(claimed)
        // Sessions came back (saved tabs or cortlandd's): not a fresh start.
        const restored = tabs.count > (explicitFresh ? 1 : 0)
        if (tabs.count === 0)
            openTab(null,
                    launch.directory.length > 0 ? launch.directory
                                                : (remoteHelper.isRemote ? "" : expandHome(config.defaultCwd)),
                    launch.command)
        return restored
    }

    // First run (Onboarding.qml). `[onboarding] done = false` is written on
    // the launch that created config.toml, so the setup waits for a launch it
    // can show on, and true once it's put away; an existing config without the
    // key is an existing user, never shown it. Not over a scripted run, a
    // remote window or a launch with a command. Sessions that came back (from
    // a cortlandd already running) don't count as having been set up: a
    // config that never finished setup gets it, so it is never skipped
    // without a word.
    property bool onboardingShown: false
    function maybeShowOnboarding() {
        if (launch.scripted) return
        if (config.value("onboarding", "done", true) !== false) return
        // Cortland was set up here before (its hooks or bar widget are in place).
        if (agentInstaller.agents.some(a => a.installed) || integrations.barWidgetInstalled) {
            config.setBool("onboarding", "done", true)
            return
        }
        if (remoteHelper.isRemote || launch.command.length > 0) return
        showOnboarding()
    }
    function showOnboarding() {
        win.onboardingShown = true
        onboarding.show()
    }

    Component.onCompleted: {
        // Before any early return below (a remote consent, a takeover): the
        // first-run setup then waits for a launch it can show on.
        if (launch.firstRun && !launch.scripted) config.setBool("onboarding", "done", false)
        const daemonCheck = launch.daemonCheck || {}
        if (daemonCheck.legacyDaemon) {
            win.legacyDaemonDetected = true
            win.reopenNoticePersistent = true
            win.reopenNotice = daemonCheck.notice || ""
        } else if (daemonCheck.buildMismatch && daemonCheck.notice) {
            win.reopenNotice = daemonCheck.notice
        }
        if (launch.takeoverNotice && launch.takeoverNotice.length > 0 && win.reopenNotice.length === 0) {
            win.reopenNoticePersistent = false
            win.reopenNotice = launch.takeoverNotice
        }
        if (remoteHelper.isRemote && remoteHelper.notice.length > 0 && win.reopenNotice.length === 0) {
            win.reopenNoticePersistent = true
            win.reopenNotice = remoteHelper.notice
        }
        if (remoteHelper.pendingConsent) {
            remoteConsentDialog.open()
            if (remoteHelper.consentMode === "auto_update")
                remoteHelper.confirmInstallOrUpdate(true)
            return
        }
        if (daemonControl.pendingTakeover) {
            takeoverDialog.open()
            return
        }
        openInitialSessions()
        maybeShowOnboarding()
    }

    // What's running, for SessionStore.quitPromptText (QuitGuard.qml).
    function runningForQuit() { return quitGuard.running() }

    // Set by the quit dialog, over keep_running_on_quit: "keep", "end" or "".
    property string quitChoice: ""
    readonly property bool endsSessionsOnQuit: quitChoice.length > 0 ? quitChoice === "end" : !config.keepRunningOnQuit

    function quitWith(choice) {
        quitChoice = choice
        // Asked about by now: saved, or not to be kept.
        for (const e of quitGuard.unsavedEditors()) e.document.discardUnsaved()
        closingConfirmed = true
        close()
    }

    // The quit dialog's Save. With sessions to keep or end, closing then asks
    // that alone; otherwise the person has answered everything.
    function saveThenQuit(hasSessions) {
        saveBeforeClose.start(quitGuard.unsavedEditors, () => { if (hasSessions) close(); else quitWith("") })
    }

    // Closing asks first when it would interrupt or lose something.
    QuitGuard {
        id: quitGuard
        window: win
        tabGrids: grids
        onAsk: (message, hasSessions, hasUnsaved) => {
            saveBeforeClose.stop()
            quitDialog.message = message
            quitDialog.hasSessions = hasSessions
            quitDialog.hasUnsaved = hasUnsaved
            quitDialog.open()
        }
        onAccepted: win.saveSession()
    }

    // --- shortcuts ---------------------------------------------------------------
    Shortcut { sequence: "Ctrl+Shift+T"; context: Qt.ApplicationShortcut; onActivated: win.newTab() }
    Shortcut { sequence: "Ctrl+Shift+Alt+T"; context: Qt.ApplicationShortcut; enabled: automation.sandboxAvailable; onActivated: win.newTab({ sandbox: true }) }
    Shortcut { sequence: "Ctrl+Shift+W"; context: Qt.ApplicationShortcut; onActivated: win.closeTab(stack.currentIndex) }
    Shortcut { sequence: "Ctrl+Shift+Alt+W"; context: Qt.ApplicationShortcut; onActivated: win.closePane() }
    Shortcut { sequence: "Ctrl+Shift+D"; context: Qt.ApplicationShortcut; onActivated: win.splitCurrent("row") }
    Shortcut { sequence: "Ctrl+Shift+Alt+D"; context: Qt.ApplicationShortcut; onActivated: win.splitCurrent("column") }
    Shortcut {
        sequence: "Ctrl+Shift+Alt+S"
        context: Qt.ApplicationShortcut
        enabled: automation.sandboxAvailable
        onActivated: win.splitCurrent("row", { sandbox: true })
    }
    Shortcut { sequences: ["Ctrl+Tab", "Ctrl+PgDown"]; context: Qt.ApplicationShortcut; onActivated: win.selectTab((stack.currentIndex + 1) % tabs.count) }
    Shortcut { sequences: ["Ctrl+Shift+Tab", "Ctrl+Shift+Backtab", "Ctrl+PgUp"]; context: Qt.ApplicationShortcut; onActivated: win.selectTab((stack.currentIndex - 1 + tabs.count) % tabs.count) }
    Shortcut { sequences: ["Ctrl+Shift+]", "Ctrl+}"]; context: Qt.ApplicationShortcut; onActivated: win.cyclePaneFocus(1) }
    Shortcut { sequences: ["Ctrl+Shift+[", "Ctrl+{"]; context: Qt.ApplicationShortcut; onActivated: win.cyclePaneFocus(-1) }
    Shortcut { sequence: "Ctrl+Alt+Left"; context: Qt.ApplicationShortcut; onActivated: win.movePaneFocus("left") }
    Shortcut { sequence: "Ctrl+Alt+Right"; context: Qt.ApplicationShortcut; onActivated: win.movePaneFocus("right") }
    Shortcut { sequence: "Ctrl+Alt+Up"; context: Qt.ApplicationShortcut; onActivated: win.movePaneFocus("up") }
    Shortcut { sequence: "Ctrl+Alt+Down"; context: Qt.ApplicationShortcut; onActivated: win.movePaneFocus("down") }
    // The oldest waiting edit: approve or reject from the keyboard.
    Shortcut { sequence: "Ctrl+Shift+Return"; context: Qt.ApplicationShortcut; enabled: approvals.count > 0; onActivated: approvals.resolveFirst(true) }
    Shortcut { sequence: "Ctrl+Shift+Backspace"; context: Qt.ApplicationShortcut; enabled: approvals.count > 0; onActivated: approvals.resolveFirst(false) }
    Shortcut { sequence: "Ctrl+Shift+S"; context: Qt.ApplicationShortcut; onActivated: win.showSessions() }
    Shortcut { sequence: "Ctrl+Shift+O"; context: Qt.ApplicationShortcut; onActivated: win.showQuickOpen() }
    Shortcut { sequence: "Ctrl+Shift+P"; context: Qt.ApplicationShortcut; onActivated: commandPalette.show(win.paletteCommands()) }
    Shortcut { sequence: "Ctrl+Shift+K"; context: Qt.ApplicationShortcut; onActivated: shortcutsOverlay.open() }
    Shortcut { sequence: "Ctrl+Shift+F"; context: Qt.ApplicationShortcut; onActivated: win.findInPane() }
    Shortcut { sequence: "Ctrl+,"; context: Qt.ApplicationShortcut; onActivated: preferences.open() }
    Shortcut { sequence: "Ctrl+Shift+B"; context: Qt.ApplicationShortcut; onActivated: win.sidebarVisible = !win.sidebarVisible }
    Shortcut { sequence: "Ctrl+Shift+A"; context: Qt.ApplicationShortcut; onActivated: { win.togglePanel("agents"); if (win.sidebarVisible) sidebar.focusPanel() } }
    Shortcut { sequence: "Ctrl+Shift+G"; context: Qt.ApplicationShortcut; onActivated: win.togglePanel("changes") }
    Shortcut { sequence: "Ctrl+Shift+E"; context: Qt.ApplicationShortcut; onActivated: { win.togglePanel("files"); if (win.sidebarVisible) sidebar.focusPanel() } }
    QueueShortcut { target: win }
    // Search always shows and focuses its field: the shortcut is how you search again.
    Shortcut {
        sequence: "Ctrl+Shift+Alt+F"
        context: Qt.ApplicationShortcut
        onActivated: { win.sidebarPanel = "search"; win.sidebarVisible = true; sidebar.focusPanel() }
    }
    Shortcut {
        sequences: ["Ctrl+Shift+.", "Ctrl+>"]
        context: Qt.ApplicationShortcut
        onActivated: config.setBool("editor", "show_hidden_files", !fileTree.showHidden)
    }
    // Jump to the next agent that needs you: waiting for input first, then done.
    Shortcut {
        sequence: "Ctrl+Shift+J"
        context: Qt.ApplicationShortcut
        onActivated: win.nextAttention()
    }
    Instantiator {
        model: 9
        delegate: Shortcut {
            required property int index
            sequence: "Alt+" + (index + 1)
            context: Qt.ApplicationShortcut
            // Alt+9 is the last tab, as in browsers.
            onActivated: win.selectTab(index === 8 ? tabs.count - 1 : index)
        }
    }

    // --- layout ------------------------------------------------------------------
    // As on the Mac: the tab strip runs along the top from the content's left
    // edge, with the band above the rail and sidebar in the window color; the
    // icon rail and the sidebar fill the left below it.
    ColumnLayout {
        anchors.fill: parent
        spacing: 0
        LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true

        RowLayout {
            Layout.fillWidth: true
            // A child that fills the height would otherwise make this row
            // claim the window's spare height too.
            Layout.fillHeight: false
            Layout.preferredHeight: 36
            Layout.maximumHeight: 36
            spacing: 0
            Rectangle {
                Layout.preferredWidth: rail.width + (win.sidebarVisible ? win.sidebarShownWidth : 0)
                Layout.fillHeight: true
                color: appTheme.mantle
            }
            Rectangle {
                visible: remoteHelper.isRemote
                Layout.preferredHeight: 36
                Layout.preferredWidth: remoteBadgeRow.implicitWidth + 20
                color: appTheme.mantle
                Rectangle {
                    anchors.centerIn: parent
                    height: 22
                    width: remoteBadgeRow.implicitWidth + 14
                    radius: 11
                    color: remoteHelper.connected ? appTheme.surface0 : appTheme.error
                    border.color: remoteHelper.connected ? appTheme.accent : appTheme.error
                    Row {
                        id: remoteBadgeRow
                        anchors.centerIn: parent
                        spacing: 6
                        Rectangle {
                            width: 7
                            height: 7
                            radius: 4
                            anchors.verticalCenter: parent.verticalCenter
                            color: remoteHelper.connected ? appTheme.success : appTheme.background
                        }
                        Text {
                            text: remoteHelper.hostName
                            color: remoteHelper.connected ? appTheme.foreground : appTheme.background
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }
                    }
                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: remoteHostMenu.popup(0, parent.height + 4) }
                    Menu {
                        id: remoteHostMenu
                        Material.roundedScale: appTheme.radius
                        MenuItem {
                            text: qsTr("Reconnect Now")
                            onTriggered: remoteHelper.reconnectNow()
                        }
                        MenuItem {
                            text: qsTr("Always update on %1").arg(remoteHelper.hostName)
                            checkable: true
                            checked: remoteHelper.alwaysUpdate
                            visible: remoteHelper.isManaged
                            onTriggered: remoteHelper.setAlwaysUpdate(checked)
                        }
                        MenuSeparator {}
                        MenuItem {
                            text: qsTr("Remove cortlandd from %1…").arg(remoteHelper.hostName)
                            onTriggered: {
                                remoteHelper.requestUninstall(remoteHelper.hostName)
                                remoteUninstallDialog.open()
                            }
                        }
                    }
                }
            }
            // Step 4c: other windows attached to the same cortlandd. Hidden
            // with one window, so a lone window looks as it always has.
            Rectangle {
                visible: multiWindow.otherWindowCount > 0
                Layout.preferredHeight: 36
                Layout.preferredWidth: windowsBadgeRow.implicitWidth + 20
                color: appTheme.mantle
                Rectangle {
                    anchors.centerIn: parent
                    height: 22
                    width: windowsBadgeRow.implicitWidth + 14
                    radius: 11
                    color: appTheme.surface0
                    border.color: appTheme.surface1
                    Row {
                        id: windowsBadgeRow
                        anchors.centerIn: parent
                        spacing: 6
                        Rectangle {
                            width: 7
                            height: 7
                            radius: 4
                            anchors.verticalCenter: parent.verticalCenter
                            color: appTheme.accent
                        }
                        Text {
                            text: multiWindow.windowsSummary
                            color: appTheme.foreground
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }
                    }
                    HoverHandler { id: windowsBadgeHover }
                    ToolTip.visible: windowsBadgeHover.hovered
                    ToolTip.delay: 300
                    ToolTip.text: multiWindow.windowsTooltip
                }
            }
            TabStrip {
                Layout.fillWidth: true
                Layout.fillHeight: true
                tabsInfo: win.tabsInfo
                currentIndex: stack.currentIndex
                onActivated: (i) => win.selectTab(i)
                onCloseRequested: (i) => win.closeTab(i)
                onMoveRequested: (from, to) => win.moveTab(from, to)
                onMenuRequested: (i, x, y) => { tabMenu.tabIndex = i; tabMenu.popup(x, y) }
                onStripMenuRequested: (x, y) => stripMenu.popup(x, y)

                Menu {
                    id: tabMenu
                    property int tabIndex: 0
                    Material.roundedScale: appTheme.radius
                    MenuItem {
                        text: qsTr("Rename Tab\u2026")
                        onTriggered: win.renameTab(tabMenu.tabIndex)
                    }
                    MenuItem {
                        text: qsTr("Rename Pane\u2026")
                        onTriggered: win.renamePane(tabMenu.tabIndex)
                    }
                    MenuItem {
                        text: qsTr("Continue in Fresh Session\u2026")
                        onTriggered: win.continueInFreshSession(tabMenu.tabIndex)
                    }
                    MenuSeparator { visible: automation.sandboxAvailable }
                    MenuItem {
                        visible: automation.sandboxAvailable
                        height: visible ? implicitHeight : 0
                        text: qsTr("New Sandboxed Tab")
                        onTriggered: win.newTab({ sandbox: true })
                    }
                    MenuItem {
                        visible: automation.sandboxAvailable
                        height: visible ? implicitHeight : 0
                        text: qsTr("Split Sandboxed Pane")
                        onTriggered: {
                            win.selectTab(tabMenu.tabIndex)
                            if (win.currentGrid)
                                win.currentGrid.splitPane(win.currentGrid.activePane, "row",
                                                          win.newPaneId(), "", [], true, { sandbox: true })
                        }
                    }
                    MenuItem {
                        visible: automation.sandboxAvailable
                        height: visible ? implicitHeight : 0
                        text: qsTr("Split Offline Sandboxed Pane")
                        onTriggered: {
                            win.selectTab(tabMenu.tabIndex)
                            if (win.currentGrid)
                                win.currentGrid.splitPane(win.currentGrid.activePane, "row", win.newPaneId(), "", [],
                                                          true, { sandbox: true, sandboxNetwork: false })
                        }
                    }
                    MenuSeparator {}
                    MenuItem {
                        text: qsTr("Close Tab")
                        onTriggered: win.closeTab(tabMenu.tabIndex)
                    }
                }

                Menu {
                    id: stripMenu
                    Material.roundedScale: appTheme.radius
                    MenuItem {
                        text: qsTr("New Tab")
                        onTriggered: win.newTab()
                    }
                    MenuItem {
                        visible: automation.sandboxAvailable
                        height: visible ? implicitHeight : 0
                        text: qsTr("New Sandboxed Tab")
                        onTriggered: win.newTab({ sandbox: true })
                    }
                    MenuItem {
                        visible: automation.sandboxAvailable
                        height: visible ? implicitHeight : 0
                        text: qsTr("New Offline Sandboxed Tab")
                        onTriggered: win.newTab({ sandbox: true, sandboxNetwork: false })
                    }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            ActivityRail {
                id: rail
                Layout.preferredWidth: rail.width
                Layout.fillHeight: true
                panel: win.sidebarPanel
                sidebarVisible: win.sidebarVisible
                // Things waiting on you, once each: an agent held by a pending
                // approval already counts through that approval.
                // Every agent in the inbox counts, panes and headless alike.
                badge: approvals.count + automation.inboxNeedsYou
                // Queue items needing you plus proposed plans, in every repository.
                queueBadge: config.queueEnabled && !remoteHelper.isRemote ? sidebar.queueAttention : 0
                onPanelClicked: (id) => win.railClicked(id)
            }

            // Where Send failures / review comments to agent goes first.
            Binding {
                target: prModel
                property: "focusedPane"
                value: win.currentGrid ? win.currentGrid.activePane : ""
            }
            Sidebar {
                id: sidebar
                visible: win.sidebarVisible
                Layout.preferredWidth: win.sidebarShownWidth
                Layout.fillHeight: true
                panel: win.sidebarPanel
                paneId: win.currentGrid ? win.currentGrid.activePane : ""
                directory: win.currentGrid && win.currentGrid.activeView ? win.currentGrid.activeView.workingDirectory : ""
                onActivated: (paneId) => win.focusPaneAnywhere(paneId)
                onOpenFile: (path, line, term) => win.openInEditor(path, line, 0, term)
                onOpenTerminal: (directory) => win.openTab(null, directory, "")
                onShowChanges: (root, sourceKind, defaultBranch, path) =>
                    win.openChanges(root, { sourceKind: sourceKind, defaultBranch: defaultBranch, focusPath: path })
                onOpenQueue: (root) => win.openQueue(root)
                onQueueOpenWorkers: (title, paneIds, done) => done(win.openQueueWorkers(title, paneIds))
                onQueueOpenDiff: (worktree, base) => win.openChanges(worktree, { sourceKind: "branch", defaultBranch: base, closeWhenGone: true })
                onQueueOpenAgent: (directory, argv, title) => win.openWorkerTab(directory, argv, title)

                // Drag the sidebar's right edge to resize it.
                Item {
                    objectName: "sidebarResize"
                    anchors.right: parent.right
                    anchors.rightMargin: -4
                    width: 8
                    height: parent.height
                    z: 10
                    HoverHandler { cursorShape: Qt.SizeHorCursor }
                    DragHandler {
                        id: resize
                        target: null
                        yAxis.enabled: false
                        property real startWidth: 0
                        property real startChosen: 0
                        onActiveChanged: {
                            if (active) {
                                startChosen = win.sidebarWidth
                                startWidth = win.sidebarShownWidth
                            } else if (win.sidebarShownWidth !== startWidth) {
                                windowState.saveSidebarWidth(win.sidebarWidth)
                            } else {
                                // Nothing moved, as when a narrow window is
                                // dragged wider: the chosen width stands.
                                win.sidebarWidth = startChosen
                            }
                        }
                        onTranslationChanged: if (active)
                            win.sidebarWidth = Math.max(180, Math.min(win.sidebarMaxWidth, startWidth + translation.x))
                    }
                }
            }

            // The tabs, and over them the proof card while it shows.
            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true
            StackLayout {
                id: stack
                anchors.fill: parent

                Repeater {
                    id: grids
                    model: tabs
                    delegate: PaneGrid {
                        id: grid
                        required property string entryTabId
                        required property int index
                        tabId: entryTabId
                        current: StackLayout.isCurrentItem
                        agentView: entryTabId === win.agentViewTabId
                        // StackLayout misses sizing a tab put in where one was
                        // just taken out (one agent view for another): the
                        // stack's size, always.
                        width: stack.width
                        height: stack.height
                        topInset: agentView ? agentViewBar.height : 0
                        covered: proofCard.shown

                        // The agent view's bar: what it shows, and the way
                        // to keep it as a tab or close it.
                        Rectangle {
                            id: agentViewBar
                            visible: grid.agentView
                            width: parent.width
                            height: Math.round(28 * config.sidebarTextScale)
                            color: appTheme.mantle
                            Rectangle {
                                anchors.bottom: parent.bottom
                                width: parent.width
                                height: 1
                                color: appTheme.surface1
                            }
                            Text {
                                anchors.left: parent.left
                                anchors.leftMargin: 10
                                anchors.right: agentViewActions.left
                                anchors.rightMargin: 10
                                anchors.verticalCenter: parent.verticalCenter
                                text: qsTr("%1 · no pane, shown here until you leave it").arg(win.agentViewLabel)
                                color: appTheme.subtext0
                                font.pixelSize: Math.round(12 * config.sidebarTextScale)
                                elide: Text.ElideRight
                            }
                            Row {
                                id: agentViewActions
                                anchors.right: parent.right
                                anchors.rightMargin: 10
                                anchors.verticalCenter: parent.verticalCenter
                                spacing: 14
                                Repeater {
                                    model: [{ label: qsTr("Keep as tab"), act: "keep" },
                                            { label: qsTr("Close"), act: "close" }]
                                    delegate: Text {
                                        id: agentViewAction
                                        required property var modelData
                                        text: modelData.label
                                        color: agentViewActionHover.hovered ? appTheme.accent : appTheme.overlay0
                                        font.pixelSize: Math.round(12 * config.sidebarTextScale)
                                        HoverHandler { id: agentViewActionHover; cursorShape: Qt.PointingHandCursor }
                                        TapHandler {
                                            gesturePolicy: TapHandler.ReleaseWithinBounds
                                            onTapped: {
                                                if (agentViewAction.modelData.act === "keep")
                                                    Qt.callLater(win.openHeadlessSession, automation.agentViewPane)
                                                else
                                                    Qt.callLater(win.closeAgentView)
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        Component.onCompleted: {
                            const state = win.pendingTabs[entryTabId]
                            delete win.pendingTabs[entryTabId]
                            const ids = paneLayout.panes(state.tree)
                            for (const id of ids) {
                                const p = (state.panes || {})[id] || {}
                                if (p.changes) addChangesPane(id, p.changes.root, p.changes)
                                else if (p.queue) addQueuePane(id, p.queue.root)
                                else if (p.editor) addEditorPane(id, p.editor.path, p.editor.line || 0, p.editor.column || 0, p.editor.term || "")
                                else addPane(id, p.cwd || "", p.command || "", p.argv || [], p.name || "", p.sandbox, p.sessionId || "")
                            }
                            customTitle = state.title || ""
                            activePane = ids.indexOf(state.activePane) >= 0 ? state.activePane : ids[0]
                            tree = state.tree
                        }
                        onEmptied: (userInitiated) => win.removeTab(index, userInitiated)
                        onSessionDirty: { win.scheduleSaveSession(); win.scheduleTabLayouts() }
                        onTreeChanged: win.scheduleTabLayouts()
                        onActivePaneChanged: win.scheduleTabLayouts()
                        onCustomTitleChanged: win.scheduleTabLayouts()
                        onOpenFile: (path, line, column) => win.openInEditor(path, line, column)
                        onClosePaneRequested: (paneId) => win.closePaneIn(grid, paneId)
                        onQueueGoToPane: (paneId) => win.focusPaneAnywhere(paneId)
                        onGoToLed: (led) => win.goToLed(led)
                        onQueueOpenWorkers: (title, paneIds, done) => done(win.openQueueWorkers(title, paneIds))
                        onQueueOpenDiff: (worktree, base) => win.openChanges(worktree, { sourceKind: "branch", defaultBranch: base, closeWhenGone: true })
                        onQueueOpenAgent: (directory, argv, title) => win.openWorkerTab(directory, argv, title)
                        onConfirmLink: (url) => win.askThen(qsTr("Open this link?"),
                            qsTr("A program in this pane printed a link to %1, which isn't a web page.").arg(url),
                            () => Qt.openUrlExternally(url))
                        onPaneFinished: (paneId, userInitiated) => removePane(paneId, userInitiated)
                    }
                }
            }
            ProofCardView {
                id: proofCardView
                anchors.fill: parent
                visible: proofCard.shown
                // The keys go back to the inbox it was opened from, else to
                // the tab now showing.
                onClosed: {
                    if (win.sidebarVisible && win.sidebarPanel === "agents") Qt.callLater(sidebar.focusPanel)
                    else win.focusShown()
                }
            }
            }
        }
    }

    function showSessions() {
        sessions.fallbackCwd = currentGrid && currentGrid.activeView ? currentGrid.activeView.workingDirectory : ""
        sessions.open()
    }
    function nextAttention() {
        // The current pane counts too while the proof card hides it.
        const next = automation.nextAttentionPane(proofCard.shown ? "" : automation.currentPaneId)
        if (next.length > 0) win.focusPaneAnywhere(next)
    }
    function showPanel(id) {
        win.sidebarPanel = id
        win.sidebarVisible = true
        sidebar.focusPanel()
    }
    // The focused pane's project: the Files panel's root (the repository),
    // or the pane's folder before that is known.
    function projectRoot() {
        if (fileTree.root.length > 0) return fileTree.root
        return currentGrid && currentGrid.activeView ? currentGrid.activeView.workingDirectory : ""
    }
    function showQuickOpen() {
        quickOpenModel.reset()
        quickOpenModel.root = win.projectRoot()
        quickOpen.query = ""
        quickOpen.open()
    }
    // Types a skill's slash command into the focused pane: with Enter for a
    // skill without arguments, else leaving the cursor after it.
    function runSkill(skill) {
        const g = win.currentGrid
        const v = g ? g.activeView : null
        if (!v || !v.isTerminal) return
        if (skill.submit) automation.sendToAgent(g.activePane, "/" + skill.name)
        else v.sendText("/" + skill.name + " ")
        g.focusPane(g.activePane)
    }

    // The command palette's entries, in the Mac app's order, each with the
    // shortcut that does the same thing.
    function paletteCommands() {
        const g = win.currentGrid
        const v = g ? g.activeView : null
        const term = v && v.isTerminal ? v : null
        const icon = {
            plus: '<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M12 9v6M9 12h6"/>',
            close: '<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M9.5 9.5l5 5M14.5 9.5l-5 5"/>',
            splitRight: '<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M12 4v16"/>',
            splitDown: '<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M3 12h18"/>',
            find: '<circle cx="11" cy="11" r="6.5"/><path d="M20 20l-4.2-4.2"/>',
            hosts: '<rect x="3" y="4" width="18" height="7" rx="2"/><rect x="3" y="13" width="18" height="7" rx="2"/><path d="M7 7.5h.01M7 16.5h.01"/>',
            up: '<path d="M12 19V7M6 11l6-6 6 6M5 3h14"/>',
            down: '<path d="M12 5v12M6 13l6 6 6-6M5 21h14"/>',
            file: '<path d="M14 3H7a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h10a2 2 0 0 0 2-2V8z"/><path d="M14 3v5h5"/>',
            clock: '<circle cx="12" cy="12" r="8.5"/><path d="M12 7.5V12l3 2"/>',
            bell: '<path d="M18 8a6 6 0 1 0-12 0c0 7-3 9-3 9h18s-3-2-3-9"/><path d="M13.7 21a2 2 0 0 1-3.4 0"/>',
            sidebar: '<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M9 4v16"/>',
            eye: '<path d="M2 12s3.5-7 10-7 10 7 10 7-3.5 7-10 7S2 12 2 12z"/><circle cx="12" cy="12" r="3"/>',
            folder: '<path d="M3 7a2 2 0 0 1 2-2h4l2 2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z"/>',
            git: '<circle cx="6" cy="6" r="2.2"/><circle cx="6" cy="18" r="2.2"/><circle cx="18" cy="9" r="2.2"/><path d="M6 8.2v7.6M18 11.2c0 3.5-3 4.3-9.8 5.6"/>',
            sparkle: '<path d="M10 3.5c.7 4.6 2.4 6.3 7 7-4.6.7-6.3 2.4-7 7-.7-4.6-2.4-6.3-7-7 4.6-.7 6.3-2.4 7-7z"/>',
            refresh: '<path d="M20 11a8 8 0 1 0-2.3 5.7"/><path d="M20 4v7h-7"/>',
            diff: '<path d="M12 4v8M8 8h8M8 18h8"/>',
            zoomIn: '<circle cx="11" cy="11" r="6.5"/><path d="M20 20l-4.2-4.2M11 8v6M8 11h6"/>',
            zoomOut: '<circle cx="11" cy="11" r="6.5"/><path d="M20 20l-4.2-4.2M8 11h6"/>',
            zoomReset: '<circle cx="11" cy="11" r="6.5"/><path d="M20 20l-4.2-4.2M10 9l1.5-1v6"/>',
            handoff: '<path d="M4 12h12M12 6l6 6-6 6"/><path d="M20 5v14"/>',
            gear: '<circle cx="12" cy="12" r="3"/><path d="M12 2v3M12 19v3M4.9 4.9l2.1 2.1M17 17l2.1 2.1M2 12h3M19 12h3M4.9 19.1L7 17M17 7l2.1-2.1"/>',
            config: '<path d="M14 3H7a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h10a2 2 0 0 0 2-2V8z"/><path d="M14 3v5h5M9 13h6M9 17h4"/>',
            queue: '<path d="M3.5 6l1.5 1.5 3-3M11 6h9.5M11 12h9.5M11 18h9.5"/><circle cx="5.5" cy="12" r="1.5"/><circle cx="5.5" cy="18" r="1.5"/>'
        }
        const list = [
            { title: qsTr("New Tab"), shortcut: "Ctrl+Shift+T", icon: icon.plus, run: () => win.newTab() },
            { title: qsTr("Close Tab"), shortcut: "Ctrl+Shift+W", icon: icon.close, run: () => win.closeTab(stack.currentIndex) },
            { title: qsTr("Split Pane Right"), shortcut: "Ctrl+Shift+D", icon: icon.splitRight,
              run: () => win.splitCurrent("row") },
            { title: qsTr("Split Pane Down"), shortcut: "Ctrl+Shift+Alt+D", icon: icon.splitDown,
              run: () => win.splitCurrent("column") },
            { title: qsTr("New Sandboxed Pane"), shortcut: "Ctrl+Shift+Alt+S", icon: icon.splitRight,
              run: () => win.splitCurrent("row", { sandbox: true }) },
            { title: qsTr("New Sandboxed Tab"), shortcut: "Ctrl+Shift+Alt+T", icon: icon.plus, run: () => win.newTab({ sandbox: true }) },
            { title: qsTr("New Offline Sandboxed Pane"), icon: icon.splitRight,
              run: () => win.splitCurrent("row", { sandbox: true, sandboxNetwork: false }) },
            { title: qsTr("New Offline Sandboxed Tab"), icon: icon.plus,
              run: () => win.newTab({ sandbox: true, sandboxNetwork: false }) },
            { title: qsTr("Close Pane"), shortcut: "Ctrl+Shift+Alt+W", icon: icon.close, run: () => win.closePane() },
            { title: qsTr("Rename Pane"), shortcut: "", icon: icon.config, run: () => win.renamePane(stack.currentIndex) },
            { title: qsTr("Find in Terminal"), shortcut: "Ctrl+Shift+F", icon: icon.find,
              run: () => win.findInPane() },
            { title: qsTr("Jump to Previous Prompt"), shortcut: "Ctrl+Shift+Up", icon: icon.up,
              run: () => { if (term) term.jumpToPrompt(-1) } },
            { title: qsTr("Jump to Next Prompt"), shortcut: "Ctrl+Shift+Down", icon: icon.down,
              run: () => { if (term) term.jumpToPrompt(1) } },
            { title: qsTr("Quick Open File"), shortcut: "Ctrl+Shift+O", icon: icon.file, run: () => win.showQuickOpen() },
            { title: qsTr("Recall Session"), shortcut: "Ctrl+Shift+S", icon: icon.clock, run: () => win.showSessions() },
            { title: qsTr("Go to Agent Needing You"), shortcut: "Ctrl+Shift+J", icon: icon.bell, run: () => win.nextAttention() },
            { title: qsTr("Toggle Sidebar"), shortcut: "Ctrl+Shift+B", icon: icon.sidebar,
              run: () => { win.sidebarVisible = !win.sidebarVisible } },
            { title: qsTr("Toggle Hidden Files"), shortcut: "Ctrl+Shift+.", icon: icon.eye,
              run: () => config.setBool("editor", "show_hidden_files", !fileTree.showHidden) },
            { title: qsTr("Zoom In"), shortcut: "Ctrl+=", icon: icon.zoomIn, run: () => { if (term) term.zoom(1) } },
            { title: qsTr("Zoom Out"), shortcut: "Ctrl+-", icon: icon.zoomOut, run: () => { if (term) term.zoom(-1) } },
            { title: qsTr("Reset Zoom"), shortcut: "Ctrl+0", icon: icon.zoomReset, run: () => { if (term) term.resetZoom() } },
            { title: qsTr("Preferences"), shortcut: "Ctrl+,", icon: icon.gear, run: () => preferences.open() },
            { title: qsTr("About Cortland and Diagnostics"), shortcut: "", icon: icon.gear,
              run: () => { preferences.page = preferences.aboutPage; preferences.open() } },
            { title: qsTr("Keyboard Shortcuts"), shortcut: "Ctrl+Shift+K", icon: icon.config, run: () => shortcutsOverlay.open() },
            { title: qsTr("Show Files Panel"), shortcut: "Ctrl+Shift+E", icon: icon.folder, run: () => win.showPanel("files") },
            { title: qsTr("Show Changes Panel"), shortcut: "Ctrl+Shift+G", icon: icon.git, run: () => win.showPanel("changes") },
            { title: qsTr("Show Search Panel"), shortcut: "Ctrl+Shift+Alt+F", icon: icon.find, run: () => win.showPanel("search") },
            { title: qsTr("Show Agents Panel"), shortcut: "Ctrl+Shift+A", icon: icon.sparkle, run: () => win.showPanel("agents") },
            { title: qsTr("Refresh File Tree"), shortcut: "", icon: icon.refresh, run: () => fileTree.refresh() },
            { title: qsTr("Show Uncommitted Changes"), shortcut: "", icon: icon.diff,
              run: () => { if (gitModel.repositoryRoot.length > 0) win.openChanges(gitModel.repositoryRoot, {}) } },
            { title: qsTr("Edit Config File"), shortcut: "", icon: icon.config, run: () => win.openInEditor(config.path) },
            { title: approvals.sessionAutoApprove ? qsTr("Stop Auto-approving Agent Edits (this session)")
                                                  : qsTr("Auto-approve Agent Edits (this session)"),
              shortcut: "", icon: icon.eye, run: () => { approvals.sessionAutoApprove = !approvals.sessionAutoApprove } },
            { title: qsTr("Continue in Fresh Session"), shortcut: "", icon: icon.handoff,
              run: () => win.continueInFreshSession(stack.currentIndex) },
            { title: qsTr("End All Sessions"), shortcut: "", icon: icon.close,
              run: () => win.askEndAllSessions() }
        ]
        // The queue (experimental), for the focused pane's repository.
        if (config.queueEnabled && !remoteHelper.isRemote) {
            list.push({ title: qsTr("Queue: Add item"), shortcut: "", icon: icon.plus, run: () => sidebar.addQueueItem() })
            list.push({ title: qsTr("Queue: Show Panel"), shortcut: "Ctrl+Shift+Q", icon: icon.queue, run: () => win.showPanel("queue") })
            list.push({ title: qsTr("Queue: Open Full Width"), shortcut: "", icon: icon.queue,
                        run: () => win.openQueue(sidebar.directory) })
        }
        if (remoteHelper.isRemote) {
            list.push({ title: qsTr("Remove cortlandd from %1…").arg(remoteHelper.hostName),
                        shortcut: "", icon: icon.close,
                        run: () => {
                            remoteHelper.requestUninstall(remoteHelper.hostName)
                            remoteUninstallDialog.open()
                        } })
        }
        for (const rh of remoteHelper.availableHosts()) {
            const target = rh.name
            list.push({ title: qsTr("Connect to Remote Host: %1").arg(target),
                        shortcut: rh.detail || "", icon: icon.hosts,
                        run: () => remoteHelper.openRemoteWindow(target) })
            if (!remoteHelper.isRemote || target !== remoteHelper.hostName) {
                list.push({ title: qsTr("Remove cortlandd from %1…").arg(target),
                            shortcut: rh.detail || "", icon: icon.close,
                            run: () => {
                                remoteHelper.requestUninstall(target)
                                remoteUninstallDialog.open()
                            } })
            }
        }
        if (!remoteHelper.isRemote)
            list.push({ title: qsTr("Show First-Run Setup"), shortcut: "", icon: icon.sparkle,
                        run: () => win.showOnboarding() })
        // Linux addition: the desktop integrations, where any apply.
        if (integrations.anyAvailable)
            list.push({ title: qsTr("Set Up Desktop Integrations"), shortcut: "", icon: icon.gear,
                        run: () => win.showIntegrations() })
        // The focused editor's commands.
        const editor = v && v.isEditorPane ? v : null
        if (editor) {
            const editorIcon = '<path d="M12 20h9"/><path d="M16.5 3.5a2.1 2.1 0 0 1 3 3L7 19l-4 1 1-4z"/>'
            list.push({ title: qsTr("Save File"), shortcut: "Ctrl+S", icon: icon.file, run: () => editor.save(false, false) })
            if (!editor.document.readOnly && !editor.document.isImage)
                list.push({ title: qsTr("Find and Replace"), shortcut: "Ctrl+H", icon: icon.find,
                            run: () => editor.openReplace() })
            if (editor.document.canFormat && !editor.readMode)
                list.push({ title: qsTr("Format Document"), shortcut: "Ctrl+Shift+Alt+I", icon: editorIcon,
                            run: () => editor.formatDocument() })
            if (!editor.readMode)
                list.push({ title: qsTr("Send Selection to Agent"), shortcut: "Ctrl+Shift+L", icon: icon.handoff,
                            run: () => editor.sendSelection() })
            if (editor.document.isMarkdown)
                list.push({ title: qsTr("Toggle Markdown Read Mode"), shortcut: "Ctrl+Shift+M", icon: icon.eye,
                            run: () => editor.toggleReadMode() })
        }
        // Skills tagged for the palette, for the focused pane's project.
        if (term) {
            for (const skill of paletteHelper.skills(term.workingDirectory)) {
                const sk = skill
                list.push({ title: qsTr("Skill: %1").arg(sk.title), shortcut: "/" + sk.name, icon: icon.sparkle,
                            run: () => win.runSkill(sk) })
            }
        }
        return list
    }

    // A file in the editor `[editor] file_open_mode` picks: Cortland's own
    // (builtin), or the person's $EDITOR (nvim when unset) in a new tab
    // beside the current one, at `line` with the `+N` that vi, nano, emacs
    // and helix all take. The built-in editor also takes the column.
    function openInEditor(path, line, column, term) {
        if (config.editorBuiltin) {
            openInBuiltinEditor(path, line || 0, column || 0, term || "")
            return
        }
        const quoted = "'" + path.replace(/'/g, "'\\''") + "'"
        const dir = path.substring(0, path.lastIndexOf("/")) || "/"
        win.openTab(null, dir, "${EDITOR:-nvim} " + (line > 0 ? "+" + line + " " : "") + quoted)
    }

    // The built-in editor: the pane already showing the file, wherever it
    // is, else a new one beside the focused pane (a new tab when the tab is
    // at its pane limit), as on the Mac.
    // `term`, from a search result, is highlighted throughout the file.
    function openInBuiltinEditor(path, line, column, term) {
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            if (!g) continue
            for (const v of g.editors()) {
                if (v.filePath !== path) continue
                win.selectTab(i)
                g.focusPane(v.paneId)
                if (line > 0) v.navigate(line, column || 1)
                if (term) v.document.searchTerm = term
                return
            }
        }
        const g = currentGrid
        if (g && g.activePane.length > 0 && g.splitWithEditor(g.activePane, "row", newPaneId(), path, line, column, true, term)) {
            leaveProof()
            return
        }
        const paneId = newPaneId()
        const panes = {}
        panes[paneId] = { editor: { path: path, line: line, column: column, term: term } }
        openTab({ tree: paneLayout.leaf(paneId), activePane: paneId, title: "", panes: panes }, "", "")
    }

    // A changes pane on `root` ({sourceKind, defaultBranch, focusPath,
    // focusLine, followedPane, scope}): the one already open for that
    // checkout and source, or a new tab beside the current one. focusLine:
    // one-based in the file as it is now (a risk warning's), 0 for the whole
    // file; it's revealed and highlighted once the pane has loaded.
    // Returns the pane's id.
    function openChanges(root, opts) {
        opts = opts || {}
        const kind = opts.sourceKind || "uncommitted"
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            if (!g) continue
            for (const v of g.changesPanes()) {
                const m = v.model
                if (m.repositoryRoot !== root || m.sourceKind !== kind
                        || (kind === "branch" && m.defaultBranch !== (opts.defaultBranch || ""))) continue
                win.selectTab(i)
                g.focusPane(v.paneId)
                const line = opts.focusLine === undefined ? -1 : opts.focusLine
                if (opts.followedPane)
                    m.showTurn(opts.followedPane, opts.focusPath || "", line, opts.scope === undefined ? -1 : opts.scope)
                else if (opts.focusPath) m.focusFile(opts.focusPath, line)
                return v.paneId
            }
        }
        const paneId = newPaneId()
        const panes = {}
        panes[paneId] = { changes: Object.assign({ root: root }, opts) }
        openTab({ tree: paneLayout.leaf(paneId), activePane: paneId, title: "", panes: panes }, "", "")
        return paneId
    }

    // The queue full width (docs/queue.md, "Every repository on one page"), the
    // one holding `root` first: the page already open, or a new tab. A remote
    // window's queues each have a pane of their own.
    function openQueue(root) {
        const remote = remoteHelper.isRemote
        if (!config.queueEnabled || (remote && !root)) return
        const open = showQueuePane(remote ? root : undefined)
        if (open) {
            if (!remote && root && open.workingDirectory !== root) open.root = root
            return
        }
        const paneId = newPaneId()
        const panes = {}
        panes[paneId] = { queue: { root: root || "" } }
        openTab({ tree: paneLayout.leaf(paneId), activePane: paneId, title: "", panes: panes }, "", "")
    }
    // Shows the queue pane that's open (for `root`, if given); null without one.
    function showQueuePane(root) {
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            if (!g) continue
            for (const v of g.queuePanes()) {
                if (root !== undefined && v.workingDirectory !== root && v.root !== root) continue
                win.selectTab(i)
                g.focusPane(v.paneId)
                return v
            }
        }
        return null
    }

    // The queue full width, with an item open, in whichever repository it is. A
    // page that's open already keeps its order.
    function openQueueItem(root, id) {
        if (!config.queueEnabled) return
        if (remoteHelper.isRemote || !showQueuePane()) openQueue(root)
        const v = currentGrid ? currentGrid.activeView : null
        if (v && v.isQueuePane) v.panel.openItem(root, id)
    }

    // The pane here, or its session opened in a tab here when only another
    // window has it. False when it's in no window.
    function goToOpenPane(paneId) {
        if (!paneId) return false
        if (gridIndexFor(paneId) >= 0) {
            focusPaneAnywhere(paneId)
            return true
        }
        const other = (multiWindow.openedElsewhere || []).find(s => s.paneId === paneId)
        if (other) {
            openElsewhereSession(other.sessionId)
            return true
        }
        // One from before this window attached, or whose tab here has closed:
        // cortlandd's own list, which leaves out workers with no pane.
        const s = session.reconcileOrphanSessions([], "", true, allPaneIds()).sessions.find(s => s.paneId === paneId)
        if (!s) return false
        openSessionTab(s, allPaneIds(), true)
        return true
    }

    // What a pane's header goes to, a lead or a worker it leads: its pane, in
    // whichever window, else a queue item in the queue view, else a worker
    // with no pane in the agent view.
    function goToLed(led) {
        if (goToOpenPane(led.pane)) return
        if (led.item) openQueueItem(led.root, led.item)
        else showAgent(led.pane || "")
    }

    // An editor showing a file the queue's folder watcher adopted follows it
    // to its new name (new-item.md → q7k2m.md).
    Connections {
        target: queueEvents
        function onChanged(root, renamed) {
            for (const r of renamed || []) {
                for (let i = 0; i < grids.count; ++i) {
                    const g = grids.itemAt(i)
                    if (!g) continue
                    for (const v of g.editors())
                        if (v.filePath === r.from && !v.modified) v.openPath(r.to, 0, 0)
                }
            }
        }
    }

    // A worktree picked in the Changes panel: this tab's changes pane shows it
    // too. One with review comments not yet sent stays where it is.
    function retargetChanges(root) {
        const g = currentGrid
        if (!g) return
        const open = g.changesPanes()
        if (open.some(v => v.model.repositoryRoot === root)) return
        let agent = ""
        for (const id of paneLayout.panes(g.tree)) {
            const v = g.views[id]
            if (v && v.isTerminal && v.agentState !== "idle" && isInWorktree(v.workingDirectory, root)) agent = id
        }
        for (const v of open)
            if (v.retarget(root, agent)) return
    }

    // An agent finished a turn that changed files: show it per
    // `[changes] show_on_agent_done`, never moving focus or the selected tab.
    // `agentPanes` are the open panes with turns in the same checkout. The
    // checkout is what gets reviewed, so it has one changes pane: whichever
    // agent finishes refreshes that pane, wherever it is. A new one goes in
    // the tab being looked at when an agent there works in this checkout,
    // else beside the agent that finished. When agents share the checkout,
    // it shows Uncommitted, the whole diff, since one turn's diff would hold
    // the other agents' edits too and still miss the rest.
    function showFinishedTurn(agentPaneId, root, agentPanes) {
        const agentTab = gridIndexFor(agentPaneId)
        if (agentTab < 0) return
        const setting = String(config.value("changes", "show_on_agent_done", "split")).toLowerCase()
        if (setting === "off") return
        agentPanes = agentPanes && agentPanes.length > 0 ? agentPanes : [agentPaneId]
        const shared = agentPanes.length > 1
        const matches = (v) => v.model.repositoryRoot === root && v.model.sourceKind === "uncommitted"

        // The checkout's pane: in the current tab, else the agent's, else any.
        const order = [stack.currentIndex, agentTab]
        for (let i = 0; i < grids.count; ++i) if (order.indexOf(i) < 0) order.push(i)
        let existing = null
        for (const i of order) {
            const g = grids.itemAt(i)
            if (g) existing = g.changesPanes().find(matches)
            if (existing) break
        }
        if (existing) {
            if (shared) existing.model.scope = 0
            else existing.model.showTurn(agentPaneId, "")
            return
        }

        // Where a new one goes: beside an agent of this checkout in the
        // current tab (its active pane when that is one), else beside the
        // agent that finished.
        let tab = agentTab
        let target = agentPaneId
        const current = win.currentGrid
        if (current && stack.currentIndex !== agentTab) {
            const here = agentPanes.filter(p => current.hasPane(p))
            if (here.length > 0) {
                tab = stack.currentIndex
                target = here.indexOf(current.activePane) >= 0 ? current.activePane : here[0]
            }
        }
        const opts = shared ? {} : { followedPane: agentPaneId }
        if (setting !== "tab" && grids.itemAt(tab).splitWithChanges(target, "row", newPaneId(), root, opts, false))
            return
        const paneId = newPaneId()
        const panes = {}
        panes[paneId] = { changes: Object.assign({ root: root }, opts) }
        openTab({ tree: paneLayout.leaf(paneId), activePane: paneId, title: "", panes: panes }, "", "", false)
    }
    Connections {
        target: turnTracker
        function onTurnFinishedWithChanges(paneId, root, agentPanes) { win.showFinishedTurn(paneId, root, agentPanes) }
    }

    // Rename Tab: an empty name goes back to the automatic title.
    function renameTab(i) {
        const g = grids.itemAt(i)
        if (!g) return
        renameDialog.grid = g
        renameField.text = g.customTitle
        renameField.placeholderText = g.title
        renameDialog.open()
    }

    // Rename Pane: names the tab's focused terminal pane, so cortland-ctl and
    // agents can address it by name. An empty name clears it.
    function renamePane(i) {
        const g = grids.itemAt(i)
        const v = g ? g.activeView : null
        if (!v || !v.isTerminal) return
        paneRenameDialog.paneId = v.paneId
        paneRenameField.text = v.paneName
        paneRenameDialog.error = ""
        paneRenameDialog.open()
    }

    ThemedDialog {
        id: paneRenameDialog
        property string paneId: ""
        property string error: ""
        title: qsTr("Rename Pane")
        anchors.centerIn: parent
        modal: true
        standardButtons: Dialog.Ok | Dialog.Cancel
        implicitWidth: Math.min(380, win.width - 80)
        Material.roundedScale: appTheme.radius
        onOpened: { paneRenameField.forceActiveFocus(); paneRenameField.selectAll() }
        // A refused name reopens the dialog with the reason (once it has
        // finished closing; opening it during the close is ignored).
        onAccepted: {
            error = automation.renamePane(paneId, paneRenameField.text)
            if (error.length > 0) Qt.callLater(open)
        }
        onRejected: error = ""
        // Only a close that isn't followed by a reopen returns focus.
        onClosed: Qt.callLater(() => {
            if (!paneRenameDialog.visible && error.length === 0) win.focusShown()
        })
        Column {
            width: paneRenameDialog.availableWidth
            spacing: 8
            Label {
                width: parent.width
                text: qsTr("Agents and cortland-ctl can use this name in place of the pane's id. Leave empty to clear it.")
                wrapMode: Text.WordWrap
                opacity: 0.7
            }
            ThemedTextField {
                id: paneRenameField
                width: parent.width
                placeholderText: qsTr("e.g. reviewer")
                onAccepted: paneRenameDialog.accept()
                onTextChanged: paneRenameDialog.error = ""
            }
            Label {
                width: parent.width
                visible: paneRenameDialog.error.length > 0
                text: paneRenameDialog.error
                color: appTheme.error
                wrapMode: Text.WordWrap
            }
        }
    }

    ThemedDialog {
        id: renameDialog
        property var grid: null
        title: qsTr("Rename Tab")
        anchors.centerIn: parent
        modal: true
        standardButtons: Dialog.Ok | Dialog.Cancel
        implicitWidth: Math.min(380, win.width - 80)
        Material.roundedScale: appTheme.radius
        onOpened: { renameField.forceActiveFocus(); renameField.selectAll() }
        onAccepted: if (grid) grid.customTitle = renameField.text.trim()
        onClosed: win.focusShown()
        Column {
            width: renameDialog.availableWidth
            spacing: 8
            Label {
                width: parent.width
                text: qsTr("Leave empty to restore the automatic title.")
                wrapMode: Text.WordWrap
                opacity: 0.7
            }
            ThemedTextField {
                id: renameField
                width: parent.width
                onAccepted: renameDialog.accept()
            }
        }
    }

    // A repository's verify.toml that came from its remote waits for an
    // answer (verify.h): one question at a time.
    VerifyDialog {
        id: verifyDialog
        onOpenFile: (path) => win.openInEditor(path)
        onClosed: Qt.callLater(() => {
            if (!verifyDialog.visible && !alertDialog.visible) win.focusShown()
        })
    }
    // An agent's risky changes (riskcenter.h).
    RiskDialog {
        id: riskDialog
        onShowChange: (w) => {
            close()
            win.openChanges(w.root, { followedPane: paneId, focusPath: w.file, focusLine: w.line || 0,
                                      scope: w.lastTurn ? 1 : 2 })
        }
        // The keys go back to the inbox it was opened from.
        onClosed: if (win.sidebarVisible && win.sidebarPanel === "agents") Qt.callLater(sidebar.focusPanel)
    }
    function showRisks(paneId, name) { riskDialog.show(paneId, name) }
    // The proof card (ProofCardView) over the tabs: a "Proof ready" row or
    // a proof line opens it. Its Merge it for a worktree is the Changes
    // panel's Merge dialog.
    function showProof(paneId) { proofCard.show(paneId); proofCardView.forceActiveFocus() }
    Connections {
        target: proofCard
        function onMergeWorktree(path, branch) { sidebar.askMerge(path) }
    }

    // An answer that couldn't be saved: said where it can't be missed.
    Connections {
        target: verifyModel
        function onTrustSaveFailed(root, message) {
            alertDialog.title = qsTr("Couldn't save your answer")
            alertDialog.text = message
            alertDialog.open()
        }
    }

    ThemedDialog {
        id: alertDialog
        property string text: ""
        anchors.centerIn: parent
        modal: true
        standardButtons: Dialog.Ok
        implicitWidth: Math.min(460, win.width - 80)
        Material.roundedScale: appTheme.radius
        Label {
            text: alertDialog.text
            wrapMode: Text.WordWrap
            width: alertDialog.availableWidth
        }
        // Escape closes it, also over a palette that is still closing.
        focus: true
        onOpened: forceActiveFocus()
        onClosed: win.focusShown()
    }

    FilterList {
        id: quickOpen
        placeholder: qsTr("Type to search files…")
        model: quickOpenModel
        titleRole: "fileName"
        subtitleRole: "relativePath"
        subtitleBelow: true
        emptyText: query.trim().length === 0 ? qsTr("Type part of a file's name or path")
                   : quickOpenModel.searching ? "" : qsTr("No matching files")
        onQueryChanged: quickOpenModel.query = query
        onActivated: (i) => win.openInEditor(quickOpenModel.pathAt(i))
        onClosed: win.focusShown()
    }

    ShortcutsOverlay {
        id: shortcutsOverlay
        onClosed: win.focusShown()
    }

    CommandPalette {
        id: commandPalette
        onClosed: win.focusShown()
    }

    function showIntegrations() {
        preferences.page = preferences.integrationsPage
        preferences.open()
    }

    Connections {
        target: remoteHelper
        function onNoticeChanged(msg) {
            if (msg && msg.length > 0) {
                win.reopenNoticePersistent = true
                win.reopenNotice = msg
            }
        }
        function onReadyToConnect() {
            remoteConsentDialog.close()
            if (daemonControl.pendingTakeover) {
                takeoverDialog.open()
                return
            }
            if (!win.legacyDaemonDetected)
                reopenOrphanSessions([])
            if (tabs.count === 0)
                openTab(null, "", launch.command)
        }
    }

    Connections {
        target: daemonControl
        function onTakeoverFinished(ok, previousLabel, wasDisplaced) {
            if (!ok) return
            takeoverDialog.close()
            if (wasDisplaced) {
                if (!win.legacyDaemonDetected)
                    reopenOrphanSessions(win.allClaimedSessionIds())
            } else {
                openInitialSessions()
            }
            win.reopenNoticePersistent = false
            win.reopenNotice = qsTr("Took over sessions from %1.")
                .arg(previousLabel && previousLabel.length > 0 ? previousLabel : qsTr("another window"))
        }
        function onAlongsideFinished(ok, otherLabel) {
            if (!ok) return
            takeoverDialog.close()
            openInitialSessions()
            win.reopenNoticePersistent = false
            win.reopenNotice = qsTr("Attached alongside %1.")
                .arg(otherLabel && otherLabel.length > 0 ? otherLabel : qsTr("another window"))
        }
    }

    // Step 4a: Explicit takeover prompt (or unsupported-daemon message) when another window is attached.
    Dialog {
        id: takeoverDialog
        Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.5) }
        anchors.centerIn: parent
        modal: true
        closePolicy: Popup.NoAutoClose
        width: Math.min(500, win.width - 48)
        Material.roundedScale: appTheme.radius

        background: Rectangle {
            color: takeoverDialog.Material.dialogColor
            radius: Math.min(10, appTheme.radius)
            border.color: appTheme.surface1
        }

        ColumnLayout {
            width: takeoverDialog.availableWidth
            spacing: 12

            Label {
                Layout.fillWidth: true
                text: daemonControl.takeoverSupported
                          ? qsTr("Sessions on %1 are open in another window (%2).")
                                .arg(daemonControl.targetName)
                                .arg(daemonControl.conflictWindowLabel)
                          : qsTr("Another window is already attached on %1.")
                                .arg(daemonControl.targetName)
                font.pixelSize: 15
                font.weight: Font.DemiBold
                wrapMode: Text.WordWrap
            }

            Label {
                Layout.fillWidth: true
                text: !daemonControl.takeoverSupported
                          ? qsTr("Update cortlandd on %1 to enable device takeover.")
                                .arg(daemonControl.targetName)
                          : daemonControl.multiAttachSupported
                            ? qsTr("Attaching alongside shares running terminals and agents with the other window; both stay open. Taking over moves them to this window and pauses the other one. Nothing is stopped either way.")
                            : qsTr("Taking over moves control of running terminals and agents to this window. The other window will be paused and told you took over. Nothing is stopped.")
                font.pixelSize: 13
                opacity: 0.85
                wrapMode: Text.WordWrap
            }

            Label {
                visible: daemonControl.takeoverError.length > 0
                Layout.fillWidth: true
                text: daemonControl.takeoverError
                color: appTheme.error
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                Item { Layout.fillWidth: true }
                Button {
                    visible: daemonControl.takeoverSupported
                    flat: true
                    enabled: !daemonControl.takeoverBusy
                    text: qsTr("Cancel")
                    onClicked: {
                        win.closingConfirmed = true
                        win.close()
                    }
                }
                Button {
                    visible: daemonControl.takeoverSupported
                    highlighted: !daemonControl.multiAttachSupported
                    flat: daemonControl.multiAttachSupported
                    enabled: !daemonControl.takeoverBusy
                    text: daemonControl.takeoverBusy && !daemonControl.alongsideBusy ? qsTr("Taking over...")
                                                                                     : qsTr("Take over here")
                    onClicked: daemonControl.requestTakeover()
                }
                // Step 4c (decision 2): a daemon with side-by-side attach
                // offers it next to takeover; neither happens without a click.
                Button {
                    visible: daemonControl.takeoverSupported && daemonControl.multiAttachSupported
                    highlighted: true
                    enabled: !daemonControl.takeoverBusy
                    text: daemonControl.alongsideBusy ? qsTr("Attaching...") : qsTr("Attach alongside")
                    onClicked: daemonControl.requestAttachAlongside()
                }
                Button {
                    visible: !daemonControl.takeoverSupported
                    highlighted: true
                    text: qsTr("Close window")
                    onClicked: {
                        win.closingConfirmed = true
                        win.close()
                    }
                }
            }
        }
    }

    // Step 3c: Consent dialog for first-connect install or managed update.
    Dialog {
        id: remoteConsentDialog
        Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.5) }
        anchors.centerIn: parent
        modal: true
        closePolicy: Popup.NoAutoClose
        width: Math.min(540, win.width - 48)
        Material.roundedScale: appTheme.radius
        property bool showDetails: false
        property bool showManualSteps: false
        property bool alwaysUpdateBox: false

        background: Rectangle {
            color: remoteConsentDialog.Material.dialogColor
            radius: Math.min(10, appTheme.radius)
            border.color: appTheme.surface1
        }

        ColumnLayout {
            width: remoteConsentDialog.availableWidth
            spacing: 12

            Label {
                Layout.fillWidth: true
                text: remoteConsentDialog.showManualSteps
                          ? qsTr("Manual install for %1").arg(remoteHelper.hostName)
                          : (remoteHelper.consentMode === "install"
                                 ? qsTr("Keep your sessions running on %1?").arg(remoteHelper.hostName)
                                 : qsTr("Update cortlandd on %1?").arg(remoteHelper.hostName))
                font.pixelSize: 16
                font.weight: Font.DemiBold
                wrapMode: Text.WordWrap
            }

            Rectangle {
                visible: !remoteHelper.tarballOfficial && !remoteConsentDialog.showManualSteps
                Layout.fillWidth: true
                implicitHeight: unofficialLabel.implicitHeight + 10
                radius: 4
                color: appTheme.surface0
                border.color: appTheme.warning
                Label {
                    id: unofficialLabel
                    anchors.fill: parent
                    anchors.margins: 6
                    text: qsTr("Unofficial build (using local override manifest)")
                    color: appTheme.warning
                    font.pixelSize: 12
                    font.weight: Font.DemiBold
                    wrapMode: Text.WordWrap
                }
            }

            Label {
                visible: !remoteConsentDialog.showManualSteps && remoteHelper.consentMode === "install"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                font.pixelSize: 13
                text: qsTr("To keep terminals and agents running on %1 after you close Cortland, lose Wi-Fi, or shut your laptop, Cortland needs a small helper there called cortlandd. When you reconnect, everything is where you left it, including output from while you were away.\n\nInstall it to ~/.local/share/cortland/remote/ on %1? About a %2 download, no admin rights needed, nothing else on %1 changes. You can remove it any time.")
                          .arg(remoteHelper.hostName)
                          .arg(remoteHelper.tarballSize)
            }

            Label {
                visible: !remoteConsentDialog.showManualSteps && remoteHelper.consentMode !== "install"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                font.pixelSize: 13
                text: qsTr("%1 has cortlandd %2; this Cortland is %3. Running sessions and agents keep going during the update.")
                          .arg(remoteHelper.hostName)
                          .arg(remoteHelper.remoteVersion)
                          .arg(remoteHelper.localVersion)
            }

            CheckBox {
                visible: !remoteConsentDialog.showManualSteps && remoteHelper.consentMode === "update" && !remoteHelper.consentBusy
                checked: remoteConsentDialog.alwaysUpdateBox
                onToggled: remoteConsentDialog.alwaysUpdateBox = checked
                text: qsTr("Always update on this host")
            }

            // Left-aligned Details… link row under the body text so it never crowds the button row.
            RowLayout {
                visible: !remoteConsentDialog.showManualSteps
                Layout.fillWidth: true
                Label {
                    text: remoteConsentDialog.showDetails ? qsTr("Hide details") : qsTr("Details…")
                    color: appTheme.accent
                    font.pixelSize: 12
                    font.weight: Font.Medium
                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: remoteConsentDialog.showDetails = !remoteConsentDialog.showDetails }
                }
                Item { Layout.fillWidth: true }
            }

            // Collapsible Details… disclosure showing source, pinned SHA-256, and remote path.
            Rectangle {
                visible: remoteConsentDialog.showDetails && !remoteConsentDialog.showManualSteps
                Layout.fillWidth: true
                implicitHeight: detailsCol.implicitHeight + 16
                radius: 6
                color: appTheme.mantle
                border.color: appTheme.surface0
                ColumnLayout {
                    id: detailsCol
                    anchors.fill: parent
                    anchors.margins: 8
                    spacing: 4
                    Label {
                        Layout.fillWidth: true
                        font.pixelSize: 11
                        font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                        wrapMode: Text.WrapAnywhere
                        text: qsTr("File: %1 (%2)").arg(remoteHelper.tarballFile).arg(remoteHelper.tarballSize)
                    }
                    Label {
                        Layout.fillWidth: true
                        font.pixelSize: 11
                        font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                        wrapMode: Text.WrapAnywhere
                        text: qsTr("Source: %1").arg(remoteHelper.tarballSource)
                    }
                    Label {
                        Layout.fillWidth: true
                        font.pixelSize: 11
                        font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                        wrapMode: Text.WrapAnywhere
                        text: qsTr("Pinned SHA-256: %1").arg(remoteHelper.tarballSha256)
                    }
                    Label {
                        Layout.fillWidth: true
                        font.pixelSize: 11
                        font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                        wrapMode: Text.WrapAnywhere
                        text: qsTr("Destination: %1").arg(remoteHelper.tarballRemotePath)
                    }
                }
            }

            // Manual install steps shown when the user clicks Cancel on first-connect install.
            Rectangle {
                visible: remoteConsentDialog.showManualSteps
                Layout.fillWidth: true
                implicitHeight: manualText.implicitHeight + 16
                radius: 6
                color: appTheme.mantle
                border.color: appTheme.surface0
                Label {
                    id: manualText
                    anchors.fill: parent
                    anchors.margins: 8
                    font.pixelSize: 11
                    font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                    wrapMode: Text.WrapAnywhere
                    text: remoteHelper.manualInstructions
                }
            }

            RowLayout {
                visible: remoteHelper.consentBusy
                Layout.fillWidth: true
                spacing: 10
                BusyIndicator { running: remoteHelper.consentBusy; implicitWidth: 20; implicitHeight: 20 }
                Label {
                    Layout.fillWidth: true
                    text: remoteHelper.consentProgress
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Label {
                visible: remoteHelper.consentError.length > 0
                Layout.fillWidth: true
                color: appTheme.error
                font.pixelSize: 12
                wrapMode: Text.WordWrap
                text: remoteHelper.consentError
            }

            Flow {
                Layout.fillWidth: true
                spacing: 8
                visible: !remoteConsentDialog.showManualSteps

                Button {
                    visible: remoteHelper.consentMode === "install"
                    enabled: !remoteHelper.consentBusy
                    highlighted: true
                    text: qsTr("Install and connect")
                    onClicked: remoteHelper.confirmInstallOrUpdate(false)
                }
                Button {
                    visible: remoteHelper.consentMode === "update"
                    enabled: !remoteHelper.consentBusy
                    highlighted: true
                    text: qsTr("Update")
                    onClicked: remoteHelper.confirmInstallOrUpdate(remoteConsentDialog.alwaysUpdateBox)
                }
                Button {
                    visible: remoteHelper.consentMode === "install"
                    enabled: !remoteHelper.consentBusy
                    text: qsTr("Connect without it")
                    onClicked: {
                        if (remoteHelper.connectWithoutDaemon()) {
                            win.closingConfirmed = true
                            win.close()
                        }
                    }
                }
                Button {
                    visible: remoteHelper.consentMode === "update"
                    enabled: !remoteHelper.consentBusy
                    text: qsTr("Not now")
                    onClicked: remoteHelper.skipUpdateAndConnect()
                }
                Button {
                    visible: remoteHelper.consentMode === "install"
                    enabled: !remoteHelper.consentBusy
                    flat: true
                    text: qsTr("Cancel")
                    onClicked: remoteConsentDialog.showManualSteps = true
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                visible: remoteConsentDialog.showManualSteps
                Button {
                    flat: true
                    text: qsTr("Copy")
                    onClicked: desktop.copyText(remoteHelper.manualInstructions)
                }
                Item { Layout.fillWidth: true }
                Button {
                    highlighted: true
                    text: qsTr("Close")
                    onClicked: {
                        win.closingConfirmed = true
                        win.close()
                    }
                }
            }
        }
    }

    // Step 3c: One-step uninstall dialog with running-session warning.
    Dialog {
        id: remoteUninstallDialog
        Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.5) }
        anchors.centerIn: parent
        modal: true
        width: Math.min(460, win.width - 48)
        Material.roundedScale: appTheme.radius
        onClosed: remoteHelper.clearUninstallState()

        background: Rectangle {
            color: remoteUninstallDialog.Material.dialogColor
            radius: Math.min(10, appTheme.radius)
            border.color: appTheme.surface1
        }

        ColumnLayout {
            width: remoteUninstallDialog.availableWidth
            spacing: 12

            Label {
                Layout.fillWidth: true
                text: qsTr("Remove cortlandd from %1").arg(remoteHelper.uninstallHost)
                font.pixelSize: 15
                font.weight: Font.DemiBold
                wrapMode: Text.WordWrap
            }

            RowLayout {
                visible: remoteHelper.uninstallBusy
                Layout.fillWidth: true
                spacing: 10
                BusyIndicator { running: remoteHelper.uninstallBusy; implicitWidth: 20; implicitHeight: 20 }
                Label {
                    Layout.fillWidth: true
                    text: remoteHelper.uninstallMessage
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Label {
                visible: !remoteHelper.uninstallBusy && remoteHelper.uninstallMessage.length > 0
                Layout.fillWidth: true
                text: remoteHelper.uninstallMessage
                font.pixelSize: 13
                wrapMode: Text.WordWrap
            }

            Label {
                visible: !remoteHelper.uninstallBusy && remoteHelper.uninstallError.length > 0
                Layout.fillWidth: true
                color: appTheme.error
                text: remoteHelper.uninstallError
                font.pixelSize: 13
                wrapMode: Text.WordWrap
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                Item { Layout.fillWidth: true }
                Button {
                    visible: remoteHelper.uninstallNeedsConfirm && !remoteHelper.uninstallBusy
                    highlighted: true
                    text: qsTr("Stop sessions and remove")
                    onClicked: remoteHelper.confirmUninstall()
                }
                Button {
                    flat: true
                    enabled: !remoteHelper.uninstallBusy
                    text: remoteHelper.uninstallNeedsConfirm ? qsTr("Cancel") : qsTr("Close")
                    onClicked: remoteUninstallDialog.close()
                }
            }
        }
    }

    PausedBanner {
        id: displacedBanner
        window: win
        visible: daemonControl.displaced
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: parent.top
        anchors.topMargin: 44
        z: 65
    }

    Rectangle {
        id: remoteDisconnectBanner
        visible: remoteHelper.isRemote && !remoteHelper.pendingConsent && !remoteHelper.connected && !daemonControl.displaced && !daemonControl.pendingTakeover
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: parent.top
        anchors.topMargin: 44
        z: 60
        width: Math.min(remoteDisconnectRow.implicitWidth + 28, win.width - 32)
        height: remoteDisconnectRow.implicitHeight + 16
        radius: Math.min(8, appTheme.radius)
        color: appTheme.mantle
        border.color: appTheme.error
        Row {
            id: remoteDisconnectRow
            anchors.centerIn: parent
            spacing: 12
            Label {
                text: qsTr("Disconnected from %1 — reconnecting… Keystrokes are ignored until reconnected.")
                          .arg(remoteHelper.hostName)
                color: appTheme.foreground
                font.pixelSize: 12
                wrapMode: Text.WordWrap
                width: Math.min(implicitWidth, win.width - 180)
                anchors.verticalCenter: parent.verticalCenter
            }
            Rectangle {
                width: reconnectBtnLabel.implicitWidth + 16
                height: 24
                radius: 4
                color: appTheme.accent
                anchors.verticalCenter: parent.verticalCenter
                Text {
                    id: reconnectBtnLabel
                    anchors.centerIn: parent
                    text: qsTr("Reconnect Now")
                    color: appTheme.accentForeground
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                }
                HoverHandler { cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: remoteHelper.reconnectNow() }
            }
        }
    }

    Rectangle {
        id: reopenBanner
        visible: win.reopenNotice.length > 0
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 16
        z: 55
        width: Math.min(reopenBannerRow.implicitWidth + 24, win.width - 32)
        height: reopenBannerRow.implicitHeight + 16
        radius: Math.min(8, appTheme.radius)
        color: appTheme.mantle
        border.color: appTheme.surface1
        Timer {
            id: reopenBannerTimer
            interval: 6000
            onTriggered: if (!win.reopenNoticePersistent) win.reopenNotice = ""
        }
        onVisibleChanged: if (visible && !win.reopenNoticePersistent) reopenBannerTimer.restart()
        Row {
            id: reopenBannerRow
            anchors.centerIn: parent
            spacing: 12
            Label {
                text: win.reopenNotice
                color: appTheme.foreground
                font.pixelSize: 12
                wrapMode: Text.WordWrap
                width: Math.min(implicitWidth, win.width - 80)
            }
            Text {
                text: "×"
                color: appTheme.foreground
                opacity: 0.75
                font.pixelSize: 14
                HoverHandler { cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: { win.reopenNoticePersistent = false; win.reopenNotice = "" } }
            }
        }
    }

    // Once, on Omarchy: what Cortland can do for the desktop. Either answer
    // puts it away for good; nothing is set up from here. In the middle of
    // the window over a dimmed terminal, so it isn't missed.
    Rectangle {
        id: integrationsCard
        property bool due: false
        // Not beside (or after) the first-run setup, which covers the same.
        visible: due && integrations.offerPending && !launch.scripted && !win.onboardingShown
        anchors.fill: parent
        z: 50
        color: Qt.rgba(0, 0, 0, 0.45)
        opacity: visible ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
        Timer { running: true; interval: 2500; onTriggered: integrationsCard.due = true }
        // The terminal underneath takes no clicks while this is up.
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: (w) => w.accepted = true }

        component CardButton: Button {
            id: cb
            property bool primary: false
            flat: true
            font.pixelSize: 15
            font.weight: primary ? Font.DemiBold : Font.Normal
            leftPadding: 20
            rightPadding: 20
            contentItem: Text {
                text: cb.text
                font: cb.font
                color: cb.primary ? appTheme.accentForeground : appTheme.foreground
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
            background: Rectangle {
                implicitHeight: 42
                radius: Math.min(6, appTheme.radius)
                color: cb.primary ? (cb.down ? Qt.darker(appTheme.accent, 1.15) : cb.hovered ? Qt.lighter(appTheme.accent, 1.08) : appTheme.accent)
                                  : (cb.hovered || cb.down ? appTheme.surface0 : "transparent")
                border.width: cb.visualFocus ? 2 : (cb.primary ? 0 : 1)
                border.color: cb.visualFocus ? appTheme.foreground : appTheme.surface1
            }
            Keys.onReturnPressed: cb.clicked()
            Keys.onEnterPressed: cb.clicked()
        }

        Rectangle {
            id: cardBox
            anchors.centerIn: parent
            width: Math.min(560, win.width - 48)
            height: cardColumn.implicitHeight + 64
            radius: Math.min(12, appTheme.radius)
            color: appTheme.mantle
            border.color: appTheme.surface1
            scale: integrationsCard.visible ? 1 : 0.96
            Behavior on scale { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
            Column {
                id: cardColumn
                x: 32
                y: 32
                width: parent.width - 64
                spacing: 16
                Label {
                    width: parent.width
                    text: qsTr("Cortland works with your Omarchy desktop")
                    font.pixelSize: 22
                    font.weight: Font.DemiBold
                    wrapMode: Text.WordWrap
                }
                Label {
                    width: parent.width
                    text: qsTr("Show agents that need you in the bar, jump to them from any workspace with Super+Shift+J, and make Cortland your default terminal. Each is optional, and nothing changes until you choose it.")
                    opacity: 0.8
                    font.pixelSize: 15
                    lineHeight: 1.2
                    wrapMode: Text.WordWrap
                }
                Row {
                    anchors.right: parent.right
                    spacing: 10
                    topPadding: 4
                    CardButton {
                        text: qsTr("Not now")
                        onClicked: integrations.dismissOffer()
                    }
                    CardButton {
                        id: cardSetUp
                        primary: true
                        text: qsTr("Set Up…")
                        onClicked: { integrations.dismissOffer(); win.showIntegrations() }
                    }
                }
            }
        }
        onVisibleChanged: if (visible) cardSetUp.forceActiveFocus(Qt.TabFocusReason)
    }

    PreferencesDialog {
        id: preferences
        anchors.centerIn: parent
        onEditConfigFile: win.openInEditor(config.path)
        onShowOnboarding: { preferences.close(); win.showOnboarding() }
        onClosed: {
            // Opened from the first-run setup: back to it.
            if (onboarding.opened) {
                onboarding.reloadAgents()
                onboarding.focusStep()
            }
            else win.focusShown()
        }
    }

    Onboarding {
        id: onboarding
        anchors.centerIn: parent
        onOpenPreferences: (page) => {
            preferences.page = ({ general: 0, terminal: 1, integrations: preferences.integrationsPage })[page]
                               ?? preferences.agentsPage
            preferences.open()
            // Keys (Esc) go to Preferences, on top, not the setup beneath.
            preferences.forceActiveFocus()
        }
        // These take the focus somewhere else: closing leaves it there.
        property bool handedOff: false
        onAboutToShow: handedOff = false
        onOpenFiles: { handedOff = true; win.showPanel("files") }
        onRecallSession: { handedOff = true; win.showSessions() }
        onOpenQueue: { handedOff = true; win.showPanel("queue") }
        onStartAgent: (command) => {
            const v = win.currentGrid && win.currentGrid.activeView ? win.currentGrid.activeView : null
            win.openTab(null, (v && v.workingDirectory) || win.expandHome(config.defaultCwd), command)
        }
        onDismissed: (finished) => {
            config.setBool("onboarding", "done", true)
            // Its last page points at Preferences → Integrations, which
            // stands in for the integrations card: no second prompt later.
            if (finished && integrations.anyAvailable && integrations.offerPending) integrations.dismissOffer()
        }
        onClosed: if (!handedOff) win.focusShown()
    }

    ThemedDialog {
        id: confirm
        property string message: ""
        property var action: null
        anchors.centerIn: parent
        modal: true
        title: qsTr("Still running")
        Material.roundedScale: appTheme.radius
        standardButtons: Dialog.Ok | Dialog.Cancel
        // Wider for a title that needs it: titles aren't wrapped, but cut.
        implicitWidth: Math.min(Math.max(460, header ? header.implicitWidth : 0), win.width - 80)
        Label {
            text: confirm.message
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            width: confirm.availableWidth
        }
        onAccepted: if (action) action()
        onClosed: win.focusShown()
    }

    ThemedDialog {
        id: endSessionsDialog
        objectName: "endSessionsDialog"
        property int count: 0
        anchors.centerIn: parent
        modal: true
        focus: true
        title: count === 1 ? qsTr("End 1 session?") : qsTr("End all %1 sessions?").arg(count)
        implicitWidth: Math.min(460, win.width - 80)
        Label {
            text: qsTr("This ends every agent and command running in cortlandd, including any that no pane shows.")
            wrapMode: Text.WordWrap
            width: endSessionsDialog.availableWidth
        }
        footer: DialogButtonBox {
            Button {
                id: endSessionsCancel
                objectName: "endSessionsCancel"
                text: qsTr("Cancel")
                flat: true
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            Button {
                objectName: "endSessionsConfirm"
                text: endSessionsDialog.count === 1 ? qsTr("End Session") : qsTr("End All Sessions")
                flat: true
                Material.foreground: appTheme.error
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
        // Once open, as the palette it was picked in gives the keys back to
        // the pane when it has closed. Cancel, so no stray key ends anything.
        onOpened: endSessionsCancel.forceActiveFocus()
        onAccepted: win.endAllSessions()
        onClosed: if (!alertDialog.visible) win.focusShown()
    }

    // A dialog's button; the default one is filled.
    component DialogButton: Button {
        id: qb
        property color textColor: appTheme.foreground
        property bool isDefault: false
        flat: true
        leftPadding: 14
        rightPadding: 14
        contentItem: Text {
            text: qb.text
            font: qb.font
            color: qb.isDefault ? appTheme.accentForeground : qb.textColor
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
        background: Rectangle {
            implicitHeight: 36
            radius: Math.min(6, appTheme.radius)
            color: qb.isDefault ? appTheme.accent : qb.hovered ? appTheme.surface0 : "transparent"
            border.width: qb.activeFocus ? 2 : 0
            border.color: qb.isDefault ? appTheme.foreground : appTheme.accent
        }
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
    }

    // Closing a pane or tab with unsaved edits. Without any, `confirm` asks.
    ThemedDialog {
        id: unsavedDialog
        objectName: "unsavedDialog"
        property string message: ""
        property var action: null
        property var unsavedEditors: null
        property bool saving: false
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        title: qsTr("Unsaved changes")
        implicitWidth: Math.min(460, win.width - 80)
        onAboutToShow: saving = false
        onOpened: unsavedSave.forceActiveFocus()
        onAccepted: if (action) action()
        onClosed: {
            win.focusShown()
            if (saving) saveBeforeClose.start(unsavedEditors, action)
        }
        Label {
            text: unsavedDialog.message
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            width: unsavedDialog.availableWidth
        }
        footer: Item {
            implicitHeight: unsavedButtons.implicitHeight + 24
            Flow {
                id: unsavedButtons
                anchors { left: parent.left; right: parent.right; top: parent.top; leftMargin: 16; rightMargin: 16 }
                layoutDirection: Qt.RightToLeft
                spacing: 8
                DialogButton {
                    id: unsavedSave
                    objectName: "unsavedSave"
                    isDefault: true
                    text: qsTr("Save")
                    onClicked: { unsavedDialog.saving = true; unsavedDialog.close() }
                }
                DialogButton {
                    objectName: "unsavedOk"
                    text: qsTr("OK")
                    onClicked: unsavedDialog.accept()
                }
                DialogButton {
                    objectName: "unsavedCancel"
                    text: qsTr("Cancel")
                    onClicked: unsavedDialog.reject()
                }
            }
        }
    }

    ThemedDialog {
        id: quitDialog
        objectName: "quitDialog"
        property string message: ""
        // Sessions that can be kept or ended, not only unsaved files or
        // programs that end with the window.
        property bool hasSessions: false
        // Files with edits: Save comes before the rest.
        property bool hasUnsaved: false
        property bool saving: false
        readonly property Item defaultButton: hasUnsaved ? quitSaveButton : !hasSessions ? quitButton : config.keepRunningOnQuit ? keepButton : endButton
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        title: qsTr("Quit Cortland?")
        implicitWidth: Math.min(580, win.width - 80)
        onAboutToShow: saving = false
        onOpened: defaultButton.forceActiveFocus()
        onClosed: {
            win.focusShown()
            if (saving) win.saveThenQuit(hasSessions)
        }

        component QuitButton: DialogButton {
            id: quitChoiceButton
            isDefault: quitDialog.defaultButton === quitChoiceButton
        }

        Label {
            text: quitDialog.message
            wrapMode: Text.WordWrap
            width: quitDialog.availableWidth
        }
        footer: Item {
            implicitHeight: quitButtons.implicitHeight + 24
            Flow {
                id: quitButtons
                anchors { left: parent.left; right: parent.right; top: parent.top; leftMargin: 16; rightMargin: 16 }
                layoutDirection: Qt.RightToLeft
                spacing: 8
                // Right to left, the default first in the corner; Tab goes on
                // from it.
                QuitButton {
                    id: quitSaveButton
                    objectName: "quitSave"
                    visible: quitDialog.hasUnsaved
                    text: qsTr("Save")
                    onClicked: { quitDialog.saving = true; quitDialog.close() }
                }
                QuitButton {
                    id: keepButton
                    visible: quitDialog.hasSessions
                    text: qsTr("Quit and keep sessions")
                    onClicked: win.quitWith("keep")
                }
                QuitButton {
                    id: endButton
                    visible: quitDialog.hasSessions
                    text: qsTr("Quit and end sessions")
                    textColor: appTheme.error
                    onClicked: win.quitWith("end")
                }
                QuitButton {
                    id: quitButton
                    visible: !quitDialog.hasSessions
                    text: qsTr("Quit")
                    onClicked: win.quitWith("")
                }
                QuitButton {
                    text: qsTr("Cancel")
                    onClicked: quitDialog.close()
                }
            }
        }
    }

    // Test runs keep their hands off the real cost history.
    readonly property bool recordsCosts: !launch.scripted || launch.sessionTest
    Connections {
        target: Qt.application
        function onAboutToQuit() {
            if (!remoteHelper.isRemote && !daemonControl.displaced && !daemonControl.pendingTakeover) {
                if (win.endsSessionsOnQuit) {
                    for (let i = 0; i < grids.count; ++i) {
                        const g = grids.itemAt(i)
                        if (g) g.closeAllSessions()
                    }
                    win.stopAllSessions()
                } else {
                    win.closeIdleSessions()
                }
            }
            if (!daemonControl.displaced && !daemonControl.pendingTakeover)
                win.saveSession()
            if (win.recordsCosts) automation.recordAllCosts()
        }
    }

    // --- control socket -----------------------------------------------------------
    Binding {
        target: automation
        property: "currentPaneId"
        value: win.currentGrid ? win.currentGrid.activePane : ""
    }

    function focusPaneAnywhere(paneId) {
        const i = gridIndexFor(paneId)
        if (i < 0) return
        selectTab(i)
        grids.itemAt(i).focusPane(paneId)
    }

    // The pane, or the agent view for a worker with no pane.
    function showAgent(paneId) {
        if (gridIndexFor(paneId) >= 0) focusPaneAnywhere(paneId)
        else if (paneId.length > 0) showAgentView(paneId)
    }

    // Whether `directory` is in the worktree at `path`, and not in another kept
    // inside its folder (Claude Code's are in .claude/worktrees).
    function isInWorktree(directory, path) {
        const inside = p => directory === p || directory.startsWith(p + "/")
        return inside(path) && !worktreeModel.worktrees.some(w => w.path.startsWith(path + "/") && inside(w.path))
    }
    // The agent states of the panes working in `path` or a folder inside it.
    function paneStatesInside(path) {
        const out = []
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            if (!g) continue
            for (const id of paneLayout.panes(g.tree)) {
                const v = g.views[id]
                if (v && v.isTerminal && isInWorktree(v.workingDirectory, path)) out.push(v.agentState)
            }
        }
        return out
    }

    // A worktree in a tab: the pane already in it if there is one, else a new
    // tab there, running `command` (an agent) when given.
    // `sandbox`: open it in a new sandboxed pane, even when one is already
    // there; `network` (default true): whether that pane keeps the network.
    function openWorktree(path, command, sandbox, network) {
        if (sandbox) {
            win.openTab(null, path, command, undefined, { sandbox: true, sandboxNetwork: network !== false })
            return
        }
        for (let i = 0; i < grids.count; ++i) {
            const g = grids.itemAt(i)
            for (const id of paneLayout.panes(g.tree)) {
                const v = g.views[id]
                // A pane anywhere inside the worktree counts, as on the Mac,
                // except worker panes (don't hijack an agent worker tab/split).
                if (v && v.isTerminal && !v.isWorkerPane && command.length === 0
                        && isInWorktree(v.workingDirectory, path)) {
                    win.focusPaneAnywhere(id)
                    return
                }
            }
        }
        win.openTab(null, path, command)
    }

    Connections {
        target: win.currentGrid && win.currentGrid.activeView && win.currentGrid.activeView.isTerminal
                ? win.currentGrid.activeView : null
        function onPromptReturned() {
            const v = win.currentGrid ? win.currentGrid.activeView : null
            if (v && v.isTerminal) changesSelection.promptReturned(win.currentGrid.activePane, v.workingDirectory)
        }
    }

    Connections {
        target: worktreeModel
        function onOpenRequested(path, command, sandbox, network) { win.openWorktree(path, command, sandbox, network) }
    }

    // Asks the tab's active agent to write a handoff, then opens a fresh
    // session that reads it.
    function continueInFreshSession(i) {
        const g = grids.itemAt(i)
        if (g) handoffs.start(g.activePane, g.customTitle)
    }

    // A tab running `argv` as a worker in `cwd`.
    function openWorkerTab(cwd, argv, title) {
        const id = newPaneId()
        const panes = {}
        panes[id] = { cwd: cwd, command: "", argv: argv }
        openTab({ tree: paneLayout.leaf(id), activePane: id, title: title, panes: panes }, "", "")
    }

    SessionsPanel {
        id: sessions
        onClosed: win.focusShown()
    }

    Connections {
        target: recall
        function onResumeRequested(cwd, argv, title) { win.openWorkerTab(cwd, argv, title) }
        function onShowRequested(paneId) { win.showAgent(paneId) }
        function onResumeRefused(reason) {
            alertDialog.title = qsTr("Can’t resume this session here yet"); alertDialog.text = reason; alertDialog.open()
        }
    }

    Connections {
        target: handoffs
        function onAlert(title, text) { alertDialog.title = title; alertDialog.text = text; alertDialog.open() }
        function onFocusPane(paneId) { win.focusPaneAnywhere(paneId) }
        function onOpenSession(cwd, argv, title) { win.openWorkerTab(cwd, argv, title) }
    }

    function gridIndexFor(paneId) {
        for (let i = 0; i < grids.count; ++i)
            if (grids.itemAt(i) && grids.itemAt(i).hasPane(paneId)) return i
        return -1
    }

    // An edit waiting for review opens the panel that shows it.
    Connections {
        target: approvals
        function onPendingChanged() {
            if (approvals.count === 0) return
            win.sidebarPanel = "agents"
            win.sidebarVisible = true
        }
    }

    Connections {
        target: notifier
        function onActivatePane(paneId, token) {
            desktop.raise(win)
            win.focusPaneAnywhere(paneId)
        }
        function onActivateQueueItem(root, id, token) {
            desktop.raise(win)
            win.openQueueItem(root, id)
        }
        function onWantAttention() { win.alert(0) }
    }

    Connections {
        target: automation
        function onSplitRequested(requestId, paneId, direction, cwd, argv, focus, options) {
            // The queue's first worker: its pane is a new background tab's
            // only pane, named as cortlandd asks; later workers split from it.
            if (paneId === "" && options.newTabTitle) {
                const newId = win.newPaneId()
                const panes = {}
                panes[newId] = { cwd: cwd || "", command: "", argv: argv, sandbox: options }
                win.openTab({ tree: paneLayout.leaf(newId), activePane: newId, title: options.newTabTitle,
                              panes: panes }, cwd, "", false)
                automation.splitDone(requestId, newId, "")
                return
            }
            const i = win.gridIndexFor(paneId)
            if (i < 0) {
                automation.splitDone(requestId, "", qsTr("Pane not found"))
                return
            }
            const newId = win.newPaneId()
            const done = grids.itemAt(i).splitPane(paneId, direction, newId, cwd, argv, focus, options)
            automation.splitDone(requestId, done ? newId : "",
                                 done ? "" : "Unable to split pane (the tab may be at its pane limit)")
        }
        function onFocusRequested(paneId) { win.focusPaneAnywhere(paneId) }
        // cortland-ctl attention, from the bar widget or a global keybinding.
        function onAttentionRequested(paneId, approvals) {
            desktop.raise(win)
            win.showAgent(paneId)
            if (approvals) win.showPanel("agents")
        }
        // Cortland closing a pane. With its tab (a queue item's run ending,
        // task close or done), the changes pane following its turns goes
        // too, so a worker alone in its tab with its turn's diff takes the
        // tab with it.
        function onCloseRequested(paneId, withTab) {
            const i = win.gridIndexFor(paneId)
            if (i < 0) return
            const g = grids.itemAt(i)
            const companions = withTab && !g.agentView ? g.panesClosingWith(paneId) : []
            g.removePane(paneId)
            // The last of them empties the tab, which closes it.
            for (const id of companions) if (g.hasPane(id)) g.removePane(id)
        }
        // cortland-ctl open-diff: read the file in the person's editor.
        function onOpenFileRequested(path) { win.openInEditor(path) }
        function onNewTabRequested(cwd, options) {
            win.openTab(null, cwd || win.expandHome(config.defaultCwd), options.command || "", undefined, options)
            // A second launch of Cortland (main.cpp) opens its tab here.
            if (options.raise) desktop.raise(win)
        }
    }
}
