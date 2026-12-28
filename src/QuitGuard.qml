import QtQuick

// The window's close check: what closing it would interrupt or lose, and
// the quit prompt when there's any. On its own so the tests can close a
// window with it without the whole of Main.qml.
QtObject {
    id: guard
    // Main.qml's window: has closingConfirmed.
    property var window: null
    // The tabs' PaneGrids: count and itemAt(i), as a Repeater has them.
    property var tabGrids: null

    // Closing would interrupt or lose something: ask first. hasSessions:
    // there are sessions the dialog can keep or end, not only unsaved files.
    // hasUnsaved: there are edits it can save.
    signal ask(string message, bool hasSessions, bool hasUnsaved)
    // The window closes: save what to reopen.
    signal accepted()

    // The editors with unsaved edits, in every tab.
    function unsavedEditors() {
        let out = []
        for (let i = 0; i < (tabGrids ? tabGrids.count : 0); ++i) {
            const g = tabGrids.itemAt(i)
            if (g && !g.agentView) out = out.concat(g.unsavedEditors())
        }
        return out
    }

    // What's running, for SessionStore.quitPromptText, with `sessions`: how
    // many sessions the quit dialog can keep or end.
    function running() {
        const r = { needsYou: 0, working: 0, idle: 0, headless: 0, queueLeads: 0, programs: [], local: [], unsaved: [],
                    otherWindows: multiWindow.otherWindowCount > 0, sessions: 0 }
        const count = tabGrids ? tabGrids.count : 0
        // Edits in an editor are this window's alone, whoever has the sessions.
        for (let i = 0; i < count; ++i) {
            const g = tabGrids.itemAt(i)
            if (g && !g.agentView) r.unsaved = r.unsaved.concat(g.unsavedFiles())
        }
        // A remote, paused or not-yet-taken-over window has no sessions of
        // its own to keep or end: only its unsaved files are asked about.
        if (remoteHelper.isRemote || daemonControl.displaced || daemonControl.pendingTakeover) return r
        if (!config.confirmClose) return r
        const inbox = automation.agentInbox
        const waiting = {}  // an edit of its waits for review
        for (const row of inbox) if (row.approvalWaiting) waiting[row.paneId] = true
        const queueLeads = automation.queueLeadPanes
        // "ready" is stopped for input, as the Agents inbox has it.
        const addAgent = a => {
            if (queueLeads.includes(a.paneId)) ++r.queueLeads
            if (a.state === "ready" || waiting[a.paneId]) ++r.needsYou
            else if (a.state === "working") ++r.working
            else ++r.idle
        }
        for (let i = 0; i < count; ++i) {
            const g = tabGrids.itemAt(i)
            // The agent view's worker is counted with the headless ones.
            if (!g || g.agentView) continue
            const s = g.runningSessions()
            s.agents.forEach(addAgent)
            r.programs = r.programs.concat(s.programs)
            r.local = r.local.concat(g.runningProcesses(true))
        }
        for (const row of inbox) {
            if (!row.headless || row.exited) continue
            addAgent(row)
            ++r.headless
        }
        r.sessions = r.needsYou + r.working + r.idle + r.programs.length
        return r
    }

    property Connections closing: Connections {
        target: guard.window
        function onClosing(close) {
            if (guard.window.closingConfirmed) {
                guard.accepted()
                return
            }
            const r = guard.running()
            const prompt = session.quitPromptText(r)
            if (prompt.length > 0) {
                close.accepted = false
                guard.ask(prompt, r.sessions > 0, r.unsaved.length > 0)
                return
            }
            guard.accepted()
        }
    }
}
