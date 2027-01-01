import QtQuick
import QtQuick.Controls
import QtQuick.Shapes
import Cortland

// The queue's tracks view (docs/queue.md, phase 3), built to the approved
// mock (docs/design/queue-tracks-mock.html) in the theme's own colors:
// green done, magenta (the theme's mauve) what needs you and review, yellow
// blocked or stale, blue running, muted waiting and draft.
//
// Wide (a pane): the header with the runner, the Needs you cards, one track
// per stack with a station per item and fix items on dashed spurs, the loose
// items' row, and the detail drawer sliding in on the right. Narrow (the
// sidebar, whose title bar names the repository and opens this full width):
// the runner and + Add in one row, then the same, with each stack on one line
// (title, a dot per phase, n/m), an item's fixes as one line ("2 fixes open")
// that opens it in the drawer, which lists them, and the drawer over the
// panel. Drag a track (or a loose item) to reorder what starts first.
//
// Empty and first-item states (docs/design/queue-empty-states-mock.html): an
// empty queue is one calm message with + Add item, and no runner or counts;
// those, and the Needs you and Tracks sections, show once there's something
// in them. A repository without checks gets one muted note with Set up checks.
//
// Everything goes through QueueModel to cortlandd as you, so Ready, Accept
// and Send back work here; the view refreshes when cortlandd says the queue
// changed.
Rectangle {
    id: view

    // Any directory in the repository.
    property string directory: ""
    // The focused pane: a queue worker's shows its queue (QueueModel.paneId).
    property string paneId: ""
    // On screen: the model only asks cortlandd while it is.
    property bool shown: true
    // Keeps model.attention (the rail's Queue badge) live while not shown:
    // a light queue_list on each change, no view.
    property bool counting: false
    // One repository's section of the full-width page (QueuePage.qml): its
    // name, runner, notes and tracks, as high as they are. The page shows its
    // cards and past runs among the other repositories' (cardPiece and the
    // other pieces), and its drawer, review box and what an action said over
    // the whole page (`overlay`, `noticeHost`).
    property bool part: false
    property Item overlay: null
    property Item noticeHost: null
    // Its name on the page, also where a card or a run says whose it is.
    property string repoLabel: ""
    // In the page: nothing is open anywhere, so this one says how to start.
    property bool showEmpty: true
    // In the page: folded to its name and a row for each piece of work, its
    // steps in columns (docs/queue.md, "Every repository on one page").
    property bool folded: false
    // In the page, with other repositories: its section is a panel of its own.
    property bool panel: false
    // In the page: a button is pressed in another section, so nothing moves.
    property bool hold: false
    property bool pressing: false
    // What the drawer covers and slides in from.
    readonly property Item frame: overlay || view
    readonly property bool narrow: frame.width < 620
    property alias model: qm
    readonly property alias drawerItem: drawer  // scripts and screenshots

    signal openFile(string path)
    signal goToPane(string paneId)
    // Open: an item's worker and reviewer panes, side by side in one tab.
    // `done(opened)` is called with whether any could be.
    signal openWorkers(string title, var paneIds, var done)
    signal openDiff(string worktree, string base)
    // Plan work with an agent, Fix with an agent: a new agent pane in `directory` running `argv`.
    signal openAgent(string directory, var argv, string title)
    // A click on its name, in the page: fold it, or open it.
    signal foldToggled()
    // A press on one of its controls, which keep the press to themselves:
    // QueuePane makes itself the active pane on it.
    signal activated()
    // Such a control is pressed, or let go.
    function press(on) {
        pressing = on
        if (on) activated()
    }

    color: panel ? appTheme.surface0 : part ? "transparent" : narrow ? appTheme.mantle : appTheme.background
    radius: panel ? px(14) : 0
    clip: !part
    // Wide tracks end in room of their own, most of which a panel's edge gives.
    implicitHeight: mainCol.implicitHeight + 2 * panelPad - (panel && !narrow && tracksSection.visible ? px(14) : 0)
    readonly property real panelPad: panel ? px(narrow ? 12 : 18) : 0
    // What's dragged shows over the sections after this one.
    readonly property bool dragging: wideTracks.dragIndex >= 0 || looseRow.dragIndex >= 0 || narrowTracks.dragIndex >= 0

    QueueModel {
        id: qm
        directory: view.directory
        paneId: view.paneId
        active: view.shown && config.queueEnabled && view.visible
        held: view.pressing || view.hold
        counting: view.counting && config.queueEnabled
    }

    // --- the look ----------------------------------------------------------------------------
    readonly property real s: config.sidebarTextScale
    function px(n) { return Math.round(n * s) }
    readonly property string mono: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
    // palette() isn't a property, so read one to follow theme changes.
    readonly property color cDone: { appTheme.foreground; return appTheme.success }
    readonly property color cNeeds: { appTheme.foreground; return appTheme.palette(5) }
    readonly property color cBlocked: { appTheme.foreground; return appTheme.warning }
    readonly property color cRunning: { appTheme.foreground; return appTheme.palette(4) }
    readonly property color cDanger: { appTheme.foreground; return appTheme.error }
    readonly property color cText: appTheme.foreground
    readonly property color cSub: appTheme.subtext0
    readonly property color cMuted: appTheme.overlay0
    readonly property color cLine: appTheme.surface0
    readonly property color cBorder: appTheme.surface1
    // The lines and edges of a section's own tracks: a step up on a panel, whose
    // surface is cLine's color.
    readonly property color cRule: panel ? appTheme.surface1 : cLine
    readonly property color cEdge: panel ? appTheme.surface2 : cBorder
    readonly property color cCard: narrow ? appTheme.background : appTheme.mantle
    // A quiet note's card: a step darker than the panel, as in the mock.
    readonly property color cNote: narrow ? appTheme.crust : appTheme.mantle
    // Text on a filled (primary) button.
    readonly property color cOnFill: appTheme.dark ? appTheme.background : "white"

    function tone(role) {
        if (role === "done") return cDone
        if (role === "review" || role === "stack_ready" || role === "stack_held") return cNeeds
        if (role === "blocked" || role === "stale") return cBlocked
        if (role === "running") return cRunning
        return cSub
    }

    // --- the data ------------------------------------------------------------------------------
    readonly property var vd: qm.view || ({})
    readonly property var needs: vd.needs || []
    readonly property var tracks: vd.tracks || []
    readonly property var loose: vd.loose || []
    readonly property var units: vd.units || []
    readonly property var counts: vd.counts || ({})
    // Folded: its rows (queue::foldedRows), and its pieces that are only drafts.
    readonly property var foldedRows: (folded && vd.folded && vd.folded.rows) || []
    readonly property int foldedDrafts: (folded && vd.folded && vd.folded.drafts) || 0
    readonly property var status: qm.status || ({})
    readonly property bool runnerOn: !!status.running
    readonly property bool hasRoot: qm.root.length > 0
    readonly property bool hasItems: needs.length > 0 || tracks.length > 0 || loose.length > 0
    // Plans agents proposed, previewed above Needs you until you add them.
    readonly property var proposals: qm.proposals || []
    // Nothing queued nor proposed: the one empty message, no runner, no sections.
    readonly property bool empty: hasRoot && qm.loaded && !hasItems && proposals.length === 0
    readonly property bool noChecks: hasRoot && qm.loaded && status.has_checks === false

    property string selected: ""
    property var detail: ({})
    property string notice: ""
    property bool noticeIsError: false
    readonly property var sel: itemById(selected)
    // The selection opened as the compact review box (a Needs you review
    // card) rather than the drawer; once it's no longer in review, the drawer.
    property bool reviewing: false
    // Not while the agent reviews it: that isn't yours yet, so the drawer.
    readonly property bool reviewOpen: reviewing && selected.length > 0 && sel !== null && sel.state === "review"
                                       && !agentReviewing(sel) && !sel.lead_asked
    readonly property bool drawerOpen: selected.length > 0 && sel !== null && !reviewOpen

    // --- Past runs (docs/queue.md, "Past runs") ------------------------------------------------------
    // Finished stacks and loose items done or dropped, newest first
    // (queue::panelView's past). Shown under the tracks, folded until opened;
    // a tap opens an item's drawer read only.
    readonly property var past: vd.past || []
    property bool pastOpen: false
    // The drawer was opened from Past runs: nothing in it changes the item.
    property bool pastSelected: false
    // Past runs whose phases show (narrow), by id; wide shows them all.
    property var pastExpanded: ({})
    function togglePast(id) {
        const e = Object.assign({}, pastExpanded)
        e[id] = !e[id]
        pastExpanded = e
    }
    function pastRunOf(id) {
        if (!id) return null
        for (const r of past) {
            if (r.id === id) return r
            for (const st of (r.stations || [])) {
                if (st.id === id) return r
                for (const f of (st.fixes || [])) if (f.id === id) return r
            }
        }
        return null
    }
    // The PR of the past run `id` is in ("" without one).
    function pastPrOf(id) {
        const r = pastRunOf(id)
        return r ? String(r.pr || "") : ""
    }
    function selectPast(id) {
        reviewing = false
        pastSelected = true
        show(id)
    }
    // "Dec 2, 2026" from an ISO time; "" without one.
    function dayText(iso) {
        if (!iso) return ""
        const d = new Date(iso)
        if (isNaN(d.getTime())) return ""
        // English month names, like the rest of the panel's text.
        const months = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"]
        return months[d.getMonth()] + " " + d.getDate() + ", " + d.getFullYear()
    }
    // "3 phases done · 1 dropped · 2 fixes · 1 fix dropped · Dec 2, 2026"; a
    // loose item's, "q9z7u · PR #7 · Done · Dec 2, 2026"
    function pastMeta(r) {
        const parts = []
        if (r.kind === "stack") {
            parts.push(r.done === 1 ? qsTr("1 phase done") : qsTr("%1 phases done").arg(r.done || 0))
            if (r.dropped) parts.push(qsTr("%1 dropped").arg(r.dropped))
            // Dropped fixes apart, as the stack's card leaves them out.
            let fixes = 0, gone = 0
            for (const st of (r.stations || []))
                for (const f of (st.is_fix ? [st] : []).concat(st.fixes || [])) f.state === "dropped" ? ++gone : ++fixes
            if (fixes) parts.push(fixes === 1 ? qsTr("1 fix") : qsTr("%1 fixes").arg(fixes))
            if (gone) parts.push(gone === 1 ? qsTr("1 fix dropped") : qsTr("%1 fixes dropped").arg(gone))
        } else {
            const st = (r.stations || [])[0] || {}
            parts.push(idLine(st, ""))
            parts.push(st.state === "dropped" ? qsTr("Dropped") : qsTr("Done"))
        }
        const day = dayText(r.finished)
        if (day) parts.push(day)
        return parts.join(" · ")
    }
    // A finished phase's review in a line: "review (opus): approved · accepted by agent".
    function pastReviewLine(p) {
        if (p.state === "dropped") return qsTr("dropped")
        const parts = []
        if (p.verdict_label)
            parts.push(p.review_model ? qsTr("review (%1): %2").arg(p.review_model).arg(p.verdict_label)
                                      : qsTr("review: %1").arg(p.verdict_label))
        if (p.accepted_by === "agent") parts.push(qsTr("accepted by agent"))
        else if (p.accepted_by === "lead") parts.push(qsTr("accepted by the lead"))
        else if (p.accepted_by === "you") parts.push(qsTr("accepted by you"))
        return parts.join(" · ")
    }
    // A run's dot: done when anything in it was accepted, else dropped.
    function pastRole(r) {
        for (const st of (r.stations || [])) if (st.state === "done") return "done"
        return "dropped"
    }
    function itemById(id) {
        if (!id) return null
        // A past run's item: a copy, as the drawer keeps it while Past runs'
        // rows (which hold the same data) come and go.
        if (pastSelected)
            for (const r of past)
                for (const st of (r.stations || [])) {
                    if (st.id === id) return JSON.parse(JSON.stringify(st))
                    for (const f of (st.fixes || [])) if (f.id === id) return JSON.parse(JSON.stringify(f))
                }
        for (const t of tracks)
            for (const st of t.stations) {
                if (st.id === id) return st
                for (const f of (st.fixes || [])) if (f.id === id) return f
            }
        for (const l of loose) {
            if (l.id === id) return l
            for (const f of (l.fixes || [])) if (f.id === id) return f
        }
        for (const n of needs) {
            if (n.id === id) return n
            // A Stack ready card's items left with uncommitted changes.
            for (const u of (n.items || [])) if (u.id === id) return u
        }
        // An accepted stack has no track: its phases are where its past run has them.
        for (const n of needs)
            if (n.role === "stack_ready" && ((n.ready || {}).phases || []).some(p => p.id === id))
                for (const r of past)
                    for (const st of (r.stations || [])) if (st.id === id) return st
        return null
    }
    // --- an item's row: a click opens its drawer, a double click its worker ----------------------
    // The drawer covers the row, so where there's something to open a click
    // waits out the double-click interval first. Kept here and by id, as a
    // refresh between the two clicks makes the rows anew.
    property string tappedRow: ""
    property bool linePressed: false  // a sidebar line, whose press isn't a Tap's
    Timer {
        id: rowTimer
        interval: Qt.styleHints.mouseDoubleClickInterval
        onTriggered: {
            // The second click is down: its release decides.
            if (qm.held || view.linePressed) { restart(); return }
            view.select(view.tappedRow)
        }
    }
    readonly property string openTip: qsTr("Its worker, and its reviewer while one runs, side by side in a tab")
    function hasWorkers(item) { return !!item && (!!item.pane || !!item.reviewer_pane) }
    function rowTapped(item) {
        if (!item || !item.id) return
        const second = rowTimer.running && tappedRow === item.id
        rowTimer.stop()
        if (second) { openItem(item.id); return }
        if (!hasWorkers(item)) { select(item.id); return }
        tappedRow = item.id
        rowTimer.start()
    }
    // Open: its worker and reviewer, as cortlandd knows them now.
    function openItem(id) {
        act("queue_show", id, {}, (res) => {
            const item = (res || {}).item || {}
            const title = item.title || id
            const panes = [item.pane, item.reviewer_pane].filter(p => !!p)
            if (!panes.length) { say(qsTr("No worker of %1 is running.").arg(title), true); return }
            openWorkers(title, panes, opened => {
                if (!opened) say(qsTr("No worker of %1 could be opened.").arg(title), true)
            })
        })
    }
    // Resume (docs/queue.md, "Resume"): its worker's session is gone, or was
    // stopped at its time limit (its ended pane still shown), but its
    // conversation is known: the same worker again, where it left off.
    function canResume(item) {
        return !!item && !!item.resumable && (!item.pane || !!item.timed_out)
               && (item.state === "review" || item.state === "blocked")
    }
    function resume(id) {
        say(qsTr("Resuming %1's worker\u2026").arg(id), false)
        act("queue_resume", id, {}, () => say(qsTr("Resumed %1's worker in its conversation.").arg(id), false))
    }
    function resumeTip(item) {
        return item && item.timed_out
            ? qsTr("Stopped at its time limit: carry on in its own conversation, worktree and sandbox, with a new limit")
            : qsTr("Its worker's session ended: start it again in its own conversation, worktree and sandbox")
    }

    function select(id) {
        reviewing = false
        pastSelected = false
        show(id)
    }
    function show(id) {
        rowTimer.stop()
        if (selected === id) { loadDetail(); return }
        selected = id
        detail = ({})
        notice = ""
        // What was open in the drawer or the box, of the last one, is closed again.
        const cards = {}
        for (const key in openTexts) if (key.startsWith("card")) cards[key] = openTexts[key]
        openTexts = cards
        loadDetail()
    }
    // Opens the item (or accepted unit) `id` as its card or its line would, from
    // outside this view: a notification, a pane's header. This queue may not
    // have been read yet, or not lately: then it's asked first. An item that's
    // gone by then is said to be.
    property var opening: null
    function openFor(id) {
        const want = { id: id }
        opening = want
        if (qm.loaded && openNow(want)) return
        qm.whenCurrent(ok => {
            if (opening !== want || openNow(want)) return
            opening = null
            say(ok ? qsTr("That isn't open any more.") : qm.error || qsTr("Couldn't read this queue."), true)
        })
    }
    function openNow(want) {
        const card = needs.find(n => n.id === want.id && (n.role === "stack_ready" || n.role === "stack_held"))
        // A stack with no card, as a phase or fix is still at work: what its
        // track's line opens.
        const track = card ? null : tracks.find(t => t.stack === want.id)
        const item = track ? trackPick(track) : itemById(want.id)
        if (!card && !item) return false
        opening = null
        if (card) openCard(card)
        else select(item.id)
        return true
    }
    // A review card opens the review box; ready/held cards open the drawer on
    // their latest phase (or loose item); the rest open the drawer directly.
    function openCard(n) {
        if (n.role === "stack_ready" || n.role === "stack_held") {
            const phases = (n.ready || n.held || {}).phases || []
            const targetId = phases.length > 0 ? phases[phases.length - 1].id : (n.loose ? n.id : "")
            if (targetId) select(targetId)
        } else if (n.role === "review" && n.kind !== "Unsent") openReview(n.id)
        else select(n.id)
    }
    // Something here isn't done yet (a push, a Mark ready): what comes of it
    // is said here.
    readonly property bool working: Object.keys(prWork).length > 0 || Object.keys(readying).length > 0
    function closeDrawer() { opening = null; rowTimer.stop(); selected = ""; detail = ({}); notice = ""; reviewing = false; pastSelected = false }
    // A review card: the compact review box, its feedback box focused with
    // `feedback`. Full details (fullDetails) opens the drawer on it.
    function openReview(id, feedback) {
        reviewing = true
        show(id)
        if (feedback) reviewBox.focusFeedback()
    }
    function fullDetails() { reviewing = false }
    function loadDetail() {
        const id = selected
        if (!id) return
        qm.request({ action: "queue_show", id: id }, (ok, res) => {
            if (id === view.selected && ok) { view.detail = res.item || ({}); view.settlePreview() }
        })
    }
    Connections {
        target: qm
        function onChanged() {
            for (const pane in view.newLeads) if (view.newLeads[pane].started) view.setNewLead(pane, null)
            view.settlePrProblems()
            view.settlePreview()
            // Not when it couldn't be read: what's typed there is kept until it can.
            if (view.selected && view.sel === null && qm.loaded && !qm.error) view.closeDrawer()
            else view.loadDetail()
        }
    }

    // "1 ready for a PR · 2 to review", from a queue's counts (or several's, added).
    function needsCountText(c) {
        const parts = []
        if (c.stack_ready) parts.push(qsTr("%1 ready for a PR").arg(c.stack_ready))
        if (c.pr_open) parts.push(c.pr_open === 1 ? qsTr("1 PR open") : qsTr("%1 PRs open").arg(c.pr_open))
        if (c.stack_held) parts.push(c.stack_held === 1 ? qsTr("1 draft fix to decide")
                                                        : qsTr("%1 draft fixes to decide").arg(c.stack_held))
        if (c.review) parts.push(qsTr("%1 to review").arg(c.review))
        if (c.blocked) parts.push(qsTr("%1 blocked").arg(c.blocked))
        if (c.stale) parts.push(qsTr("%1 stale").arg(c.stale))
        return parts.join(" · ")
    }

    function say(text, isError) { notice = text; noticeIsError = !!isError }
    // A queue action as you; `then` runs when it worked, `failed` (with the
    // error) when it didn't, in place of saying the error as it is.
    function act(action, id, extra, then, failed) {
        const req = Object.assign({ action: action, id: id }, extra || {})
        qm.request(req, (ok, res) => {
            if (!ok) {
                const err = res === undefined || res === null ? "" : String(res)
                if (failed) failed(err)
                else view.say(err || qsTr("That didn't work."), true)
                return
            }
            view.say("", false)
            if (then) then(res)
        })
    }
    // The lead picker under `anchor`, for `target`: {id (an item or a stack), stack?, lead?}.
    function changeLead(target, anchor) { leadPicker.openFor(target, anchor) }
    // New leads asked for here, by the closed lead's pane: {} until cortlandd
    // has answered and the queue shows it, {error} when it couldn't start.
    property var newLeads: ({})
    function setNewLead(pane, state) {
        const all = Object.assign({}, newLeads)
        if (state) all[pane] = state
        else delete all[pane]
        newLeads = all
    }
    // An agent that takes over all `pane` led, of which `id` is one.
    function newLead(id, pane) {
        if (newLeads[pane] && !newLeads[pane].error) return
        setNewLead(pane, {})
        act("queue_new_lead", id, {}, () => { setNewLead(pane, { started: true }); qm.refresh() },
            err => setNewLead(pane, { error: err || qsTr("that didn't work") }))
    }
    // A question to cortlandd that says nothing either way.
    function ask(action, id, extra, then) {
        qm.request(Object.assign({ action: action, id: id }, extra || {}), (ok, res) => { if (ok) then(res) })
    }
    // Review's actions, the drawer's and the review box's alike. Send back
    // takes its feedback from `field` (a text box), which it empties when
    // sent, or focuses when there's none.
    function accept(id, then) { act("queue_accept", id, {}, then) }
    // The agent is reviewing it: no Accept / Send back until its verdict
    // lands (cortlandd refuses them too), only Decide without the reviewer.
    function agentReviewing(item) { return !!item && item.state === "review" && item.agent_review === "reviewing" }
    // The escape: stop the reviewer (its pane closes), then it's yours.
    function decideWithoutReviewer(id) {
        act("queue_decide", id, {}, () => say(qsTr("Stopped the reviewer: %1 is yours to decide.").arg(id), false))
    }
    function sendBack(id, field, then) {
        const text = field.text.trim()
        if (!text) { say(qsTr("Write the feedback first."), true); field.forceActiveFocus(); return }
        // Still on the item it went for: another's box isn't emptied.
        act("queue_send_back", id, { text: text }, (res) => { if (view.selected === id) field.text = ""; if (then) then(res) })
    }
    function openItemDiff(item) { openDiff(item.worktree, item.base || qm.defaultBranch) }

    // --- Stack ready: the stack's one PR -------------------------------------------------------
    // Its branch (the newest accepted item's) holds every phase. Open diff
    // opens it against its base in a checkout of it (cortlandd reuses the
    // item's worktree or makes one); Open PR pushes the branch, creates its
    // PR unless one is open, and opens it in the browser; never merges.
    function copyBranch(branch) {
        desktop.copyText(branch)
        say(qsTr("Copied %1").arg(branch), false)
    }
    function openStackDiff(stack) {
        act("queue_stack_diff", stack, {}, (res) => openDiff(res.worktree, res.base || qm.defaultBranch))
    }
    // --- what's at work on its PR: Open PR, Push to PR, Preview, Refresh --------------------------
    // By unit (a stack or a loose item), so one card's push (git and gh can
    // take a minute) never swallows a click on another's, and its card and
    // the drawer say the same. {phase}: "opening", "updating", "previewing",
    // "checking" (origin and GitHub asked what became of it) or "unsure"
    // (they couldn't be: only Check again is offered, never a second push).
    property var prWork: ({})
    // Why the last one failed, by unit, beside its button until the next try.
    property var prProblems: ({})
    // Why a fix couldn't be started, the same: kept while the card offers one.
    property var fixProblems: ({})
    property var rerunProblems: ({})  // why Re-run CI didn't, while the card still offers it
    property var branchProblems: ({})  // and Update branch
    function withKey(map, key, value) {
        const m = Object.assign({}, map)
        if (value) m[key] = value
        else delete m[key]
        return m
    }
    function setPrWork(unit, phase) { prWork = withKey(prWork, unit, phase ? { phase: phase } : null) }
    function setPrProblem(unit, text) {
        prProblems = withKey(prProblems, unit, text)
        if (fixProblems[unit]) fixProblems = withKey(fixProblems, unit, "")
        if (rerunProblems[unit]) rerunProblems = withKey(rerunProblems, unit, "")
        if (branchProblems[unit]) branchProblems = withKey(branchProblems, unit, "")
    }
    function prPhase(unit) { return (prWork[unit] || {}).phase || "" }
    function prBusy(unit) { return !!prWork[unit] && prPhase(unit) !== "unsure" }
    // `action`: what its button does. Re-run CI's and Update branch's work is
    // said on its own button, whichever that is; the others keep their label.
    function prLabel(unit, label, action) {
        const p = prPhase(unit)
        if (p === "rerunning") return action === "rerun_ci" ? qsTr("Re-running CI\u2026") : label
        if (p === "branching") return action === "update_branch" ? qsTr("Updating branch\u2026") : label
        return p === "opening" ? qsTr("Opening PR\u2026") : p === "updating" ? qsTr("Updating PR\u2026")
             : p === "unsure" ? qsTr("Check again") : p ? qsTr("Checking\u2026") : label
    }
    // What's beside the button: this panel's failure, else one cortlandd
    // kept as nobody was waiting for it any more.
    function prProblem(unit, next) {
        const mine = prProblems[unit] || fixProblems[unit] || rerunProblems[unit] || branchProblems[unit]
        if (mine) return mine
        return prWork[unit] || !next ? "" : [next.problem, (next.also || {}).problem, (next.update || {}).problem].filter(x => x).join("\n")
    }
    // A failure is over once its PR is there, or someone is at it again; and a
    // refused push's once the card itself says it conflicts.
    function settlePrProblems() {
        for (const n of needs) {
            if (!n.next || prWork[n.id]) continue
            const fixing = n.next.action === "start_fix"
            if (prProblems[n.id] && (prOpen(n.next) || n.next.action === "publishing" || n.next.action === "go_to_agent" || fixing))
                prProblems = withKey(prProblems, n.id, "")
            if (fixProblems[n.id] && !fixing) fixProblems = withKey(fixProblems, n.id, "")
            if (rerunProblems[n.id] && n.next.action !== "rerun_ci" && !n.next.also) rerunProblems = withKey(rerunProblems, n.id, "")
            if (branchProblems[n.id] && !n.next.update) branchProblems = withKey(branchProblems, n.id, "")
        }
    }
    // What a fix's agent is doing, as nextStep says it, or `live` (the unit's in
    // QueueModel's or QueueOverview's `fixes`), which is newer; null for nothing.
    function agentLine(live, next) {
        if (!next || !next.agent) return null
        const commits = next.status === "fix_commits" && next.action !== "go_to_agent"
        const line = live ? (commits ? live.commits : live.fixing) : next.agent
        return line && line.text ? line : null
    }
    // It's at the fix, and nothing is the person's to do: going there is theirs
    // to choose, so it isn't the filled button.
    function agentAtWork(line, next) { return !!line && line.state === "working" && next.action === "go_to_agent" }
    // Its PR is there with everything accepted, however that does on GitHub.
    function prOpen(next) { return !!next && (next.status === "published" || next.action === "view_pr") }
    // A preview is over once its unit is held by a fix or another commit is
    // accepted: what it showed isn't what a push would do.
    function settlePreview() {
        if (!confirmPush) return
        const held = needs.some(n => n.id === confirmPush.stack && n.role === "stack_held")
        const n = nextOf(confirmPush.stack)
        if (held || (n && n.expect_commit && n.expect_commit !== confirmPush.expect.expect_commit)) confirmPush = null
    }
    // The unit's next step as shown now: its card's, else the drawer's.
    function nextOf(unit) {
        for (const n of needs) if (n.id === unit && n.next) return n.next
        const i = detail ? detail.integration : null
        return i && i.unit === unit ? qm.nextStep(i) : null
    }
    // `expect`: what the card showed, which the push must still find
    // (expect_commit, expect_base, and after a preview expect_remote).
    // Whatever happens, origin and GitHub are asked again after it, so the
    // card says what it did, or didn't.
    function openStackPr(stack, expect, update) {
        if (prBusy(stack)) return  // its buttons say so, disabled
        setPrWork(stack, update ? "updating" : "opening")
        setPrProblem(stack, "")
        say(update ? qsTr("Pushing the branch and updating its pull request\u2026")
                   : qsTr("Pushing the branch and opening its pull request\u2026"), false)
        const req = Object.assign({ action: "queue_stack_pr", id: stack }, expect || {})
        qm.request(req, (ok, res, unanswered) => {
            if (confirmPush && confirmPush.stack === stack) confirmPush = null
            if (unanswered) { findOutPr(stack, String(res)); return }
            if (!ok) {
                setPrWork(stack, "")
                setPrProblem(stack, String(res))
                say(String(res), true)
                qm.refreshRemote()
                return
            }
            // Until the card shows the PR: not Open PR again meanwhile.
            setPrWork(stack, "checking")
            qm.refreshRemote(() => setPrWork(stack, ""))
            Qt.openUrlExternally(res.url)
            // Push to PR: the fix's commit went onto the PR's own branch.
            const onto = res.pr_branch && res.pr_branch !== res.branch
            const hooks = res.hooks_skipped ? " " + res.hooks_skipped : ""
            say((onto ? qsTr("Pushed %1 to %2 and opened its pull request.").arg(res.branch).arg(res.pr_branch)
                : res.existing ? qsTr("Pushed %1 and opened its pull request.").arg(res.branch)
                : qsTr("Created the pull request for %1 onto %2.").arg(res.branch).arg(res.base)) + hooks, false)
        })
    }
    // It was sent and no answer came (`why`), so it may have gone through or
    // be at it still: cortlandd, origin and GitHub are asked, and nothing is
    // sent again but by another click, on what they say.
    function findOutPr(unit, why) {
        const told = (text, isError) => { setPrProblem(unit, isError ? text : ""); say(text, isError) }
        setPrWork(unit, "checking")
        told(qsTr("%1 Checking what became of it before anything is sent again\u2026").arg(why), true)
        qm.refreshRemote(ok => {
            if (!ok) {
                setPrWork(unit, "unsure")
                told(qsTr("Couldn't find out whether its pull request was opened or updated. Check again before another try."), true)
                return
            }
            setPrWork(unit, "")
            const n = nextOf(unit)
            if (prOpen(n)) told(qsTr("No answer came, but its pull request is there with everything accepted."), false)
            else if (n && n.action === "publishing") told(qsTr("Cortland is still at it: the card shows the pull request when it's done."), false)
            else if (n && n.problem) { setPrProblem(unit, ""); say(n.problem, true) }
            else if (n && n.enabled) told(qsTr("No answer came, and nothing shows it went through. You can try %1 again.").arg(n.label), true)
            else told("", false)
        })
    }
    function dismissStack(stack) { act("queue_stack_dismiss", stack) }
    // The next step (docs/queue.md, "The next step"): the one action a
    // card or the drawer offers for a stack's accepted work, from its
    // integration view (queuenext.h's nextStep).
    function expectOf(next) {
        const e = {}
        if (next.expect_commit) e.expect_commit = next.expect_commit
        if (next.expect_base) e.expect_base = next.expect_base
        return e
    }
    function runNext(stack, next) {
        if (prPhase(stack) === "unsure") { findOutPr(stack, qsTr("No answer came.")); return }
        if (!next || !next.enabled) return
        if (next.action === "open_pr" || next.action === "push_to_pr")
            openStackPr(stack, expectOf(next), next.action === "push_to_pr")
        else if (next.action === "preview_push") previewPush(stack, next)
        else if (next.action === "start_fix") startFix(stack)
        else if (next.action === "rerun_ci") rerunCi(stack)
        else if (next.action === "update_branch") updateBranch(stack)
        else if (next.action === "go_to_agent") goToPane(next.pane)
        else if (next.action === "refresh") refreshRemote(stack)
        else if (next.action === "view_pr" && next.view_url) Qt.openUrlExternally(next.view_url)
    }
    // Merge readiness's own button: check the accepted work combined with
    // its target, stop that, or ask origin again. None of them publishes.
    function runMerge(unit, merge) {
        if (merge.action === "check")
            act("queue_merge_check", unit, {}, (res) => {
                const c = (res || {}).candidate || {}
                say(res && res.started === false ? (c.headline || "")
                    : qsTr("Checking it with %1. Nothing is pushed or merged.").arg(merge.target_branch), false)
            })
        else if (merge.action === "cancel") act("queue_merge_check", unit, { cancel: true })
        else if (merge.action === "refresh") refreshRemote(unit)
        else if (merge.action === "start_fix") startFix(unit)
        else if (merge.action === "go_to_agent") goToPane(merge.pane)
    }
    // Fix with an agent: cortlandd finds what's wrong with its PR and makes a
    // worktree on its branch, and the agent opens there in a new tab; or goes
    // to the one that's open already. Nothing is pushed: what it commits is
    // yours to accept with Update PR.
    function startFix(unit) {
        if (prBusy(unit)) return
        const title = unitTitle(unit)
        setPrWork(unit, "checking")
        setPrProblem(unit, "")
        say(qsTr("Opening an agent on its branch\u2026"), false)
        act("queue_start_fix", unit, {}, (res) => {
            setPrWork(unit, "")
            const r = res || {}
            if (r.pane) goToPane(r.pane)
            else openAgent(r.worktree || "", r.argv || [], qsTr("Fix \u00b7 %1").arg(title))
        }, (err) => {
            const text = err || qsTr("That didn't work.")
            setPrWork(unit, "")
            fixProblems = withKey(fixProblems, unit, text)
            say(text, true)
        })
    }
    // Re-run CI: cortlandd asks GitHub to run the failed and cancelled jobs
    // of its PR again. When GitHub refuses, the card keeps saying why.
    function rerunCi(unit) {
        if (prBusy(unit)) return
        setPrWork(unit, "rerunning")
        setPrProblem(unit, "")
        act("queue_rerun_ci", unit, {}, (res) => {
            setPrWork(unit, "")
            const r = res || {}
            say((r.runs || []).length ? qsTr("GitHub is running the checks again.")
                : r.ci === "pending" ? qsTr("Nothing was re-run: CI is running already.")
                : r.ci === "pass" ? qsTr("Nothing was re-run: all checks passed by now.")
                : qsTr("Nothing was re-run: no check is failing now."), false)
        }, (err) => {
            const text = err || qsTr("That didn't work.")
            setPrWork(unit, "")
            rerunProblems = withKey(rerunProblems, unit, text)
            say(text, true)
        })
    }
    // Update branch: cortlandd asks GitHub to merge the PR's base into its
    // branch. The card says it's under way until that merge is there.
    function updateBranch(unit) {
        if (prBusy(unit)) return
        setPrWork(unit, "branching")
        setPrProblem(unit, "")
        act("queue_update_branch", unit, {}, (res) => {
            setPrWork(unit, "")
            say(qsTr("GitHub is updating the branch."), false)
        }, (err) => {
            const text = err || qsTr("That didn't work.")
            setPrWork(unit, "")
            branchProblems = withKey(branchProblems, unit, text)
            say(text, true)
        })
    }
    // The unit's title: its card's, else the drawer's.
    function unitTitle(unit) {
        for (const n of needs) if (n.id === unit && n.title) return n.title
        const i = detail ? detail.integration : null
        return i && i.unit === unit && i.title ? i.title : unit
    }
    function refreshRemote(unit) {
        if (prBusy(unit)) return
        setPrWork(unit, "checking")
        setPrProblem(unit, "")
        say(qsTr("Asking origin and GitHub\u2026"), false)
        qm.refreshRemote(ok => {
            setPrWork(unit, "")
            const text = ok ? "" : qsTr("Couldn't ask origin and GitHub. Try again.")
            setPrProblem(unit, text)
            say(text, !ok)
        })
    }
    // Someone else pushed to the PR's branch: the preview checks
    // everything and pushes nothing; what it found is shown with Push
    // anyway, which pushes only if origin still has what it showed.
    property var confirmPush: null  // {stack, note, expect}
    function previewPush(stack, next) {
        if (prBusy(stack)) return
        setPrWork(stack, "previewing")
        setPrProblem(stack, "")
        const req = Object.assign({ action: "queue_stack_pr", id: stack, preview: true }, expectOf(next))
        qm.request(req, (ok, res) => {
            setPrWork(stack, "")
            if (!ok) {  // a preview pushes nothing, answered or not
                if (confirmPush && confirmPush.stack === stack) confirmPush = null
                setPrProblem(stack, String(res))
                say(String(res), true)
                qm.refreshRemote()
                return
            }
            const expect = expectOf(next)
            expect.expect_remote = res.remote_head || ""
            confirmPush = { stack: stack, expect: expect,
                            note: res.foreign_note || qsTr("Update PR would move %1 from %2 to %3.")
                                      .arg(res.pr_branch || "").arg(String(res.remote_head || "").slice(0, 7))
                                      .arg(String(res.commit || "").slice(0, 7)) }
        })
    }
    // A running time as "40s", "2m 40s" or "1h 5m".
    function elapsedText(ms) {
        const t = Math.max(0, Math.floor(ms / 1000))
        if (t < 60) return qsTr("%1s").arg(t)
        if (t < 3600) return qsTr("%1m %2s").arg(Math.floor(t / 60)).arg(t % 60)
        return qsTr("%1h %2m").arg(Math.floor(t / 3600)).arg(Math.floor(t % 3600 / 60))
    }
    function toneOf(t) { return t === "done" ? cDone : t === "needs" ? cNeeds : t === "blocked" ? cBlocked : t === "run" ? cRunning : cSub }
    // The card's PR once Open PR made it; the card's first line has its number.
    function prOpenedText(r) {
        if (!r || !r.pr_url) return ""
        return r.pr_current ? qsTr("PR opened") : qsTr("PR opened, branch changed since")
    }
    // "1 · Parser · review (opus): approved · accepted by agent · 2 evidence files"
    function phaseLine(p) {
        const parts = [p.label]
        if (p.verdict_label)
            parts.push(p.review_model ? qsTr("review (%1): %2").arg(p.review_model).arg(p.verdict_label)
                                      : qsTr("review: %1").arg(p.verdict_label))
        parts.push(p.accepted_by === "agent" ? qsTr("accepted by agent")
                   : p.accepted_by === "lead" ? qsTr("accepted by the lead")
                   : p.accepted_by === "you" ? qsTr("accepted by you") : qsTr("accepted"))
        if (p.evidence) parts.push(p.evidence === 1 ? qsTr("1 evidence file") : qsTr("%1 evidence files").arg(p.evidence))
        return parts.join(" · ")
    }
    // A fix's name in a row (panelView's fix_label): what it fixes, not the
    // "Fix: Fix: …" its title may be.
    function fixName(f) { return f ? String(f.fix_label || f.title || f.id || "") : "" }
    // The same where nothing else says it's a fix: "Fix: …", once.
    function fixHeading(f) {
        const name = fixName(f)
        return /^fix\b/i.test(name) ? name : qsTr("Fix: %1").arg(name)
    }
    // An item's title, a fix's included.
    function titleOf(item) { return item ? (item.fix_label ? fixHeading(item) : item.title || "") : "" }
    function fixLine(f) {
        return fixHeading(f) + " · " + (f.open ? qsTr("%1, not on this branch yet").arg(f.state) : f.state)
              + (f.from_review ? " · " + qsTr("from the review") : "")
    }

    // --- stacks: what's next, counts, Mark ready ------------------------------------------------
    // The stack's next phase after `id` (a phase, or a fix: after the phase
    // it fixes) when that's a draft: Accept & start next marks it ready, as
    // Accept alone leaves it a draft and nothing starts. Null otherwise.
    function nextDraftAfter(id) {
        if (!id) return null
        for (const t of tracks) {
            const st = t.stations || []
            const at = st.findIndex(s => s.id === id || (s.fixes || []).some(f => f.id === id))
            if (at < 0) continue
            const next = st.slice(at + 1).find(s => s.state !== "done" && !s.is_fix)
            return next && next.state === "draft" ? next : null
        }
        return null
    }
    function acceptAndStartNext(id, then) {
        const next = nextDraftAfter(id)
        // The next phase is in this item's queue, whichever is shown by the
        // time the accept is answered (the focused pane changed, say).
        const root = qm.root
        accept(id, (res) => {
            if (next) act("queue_ready", next.id, root ? { cwd: root } : {}, () => { if (then) then(res) })
            else if (then) then(res)
        })
    }
    // A track's phases and fixes (a fix of a fix too), done and in all, as the
    // Stack not ready card counts them.
    function trackCounts(t) {
        const c = { phases: 0, phasesDone: 0, fixes: 0, fixesDone: 0 }
        for (const s of (t && t.stations) || []) {
            if (!s.is_fix) {
                ++c.phases
                if (s.state === "done") ++c.phasesDone
            }
            for (const f of (s.is_fix ? [s] : []).concat(s.fixes || [])) {
                ++c.fixes
                if (f.state === "done") ++c.fixesDone
            }
        }
        return c
    }
    // The compact line's count: of the dots it draws, one per station. Its
    // fixes are counted apart (FixBadge), and the tooltip says both.
    function trackCountText(t) {
        const st = (t && t.stations) || []
        return st.filter(s => s.state === "done").length + "/" + st.length
    }
    function trackCountTip(t) {
        const c = trackCounts(t)
        let s = c.phases === 1 ? qsTr("%1 of 1 phase done").arg(c.phasesDone)
                               : qsTr("%1 of %2 phases done").arg(c.phasesDone).arg(c.phases)
        if (c.fixes > 0) s += " · " + fixesText(c)
        return s
    }
    function fixesText(c) {
        if (c.fixes === 1) return c.fixesDone ? qsTr("1 fix, done") : qsTr("1 fix, open")
        return qsTr("%1 of %2 fixes done").arg(c.fixesDone).arg(c.fixes)
    }
    // Fixes in one line (the sidebar's FixBadge): "2 fixes open", what of them
    // needs you, or "2 fixes done", and the one its dot shows: the first that
    // needs you, else that runs, else any open.
    function fixSummary(fixes) {
        const list = fixes || []
        const open = list.filter(f => f.state !== "done" && f.state !== "dropped")
        // As the Needs you cards: not while its agent review or its lead has it.
        const yours = open.filter(f => f.role === "stale" || (f.role === "review" && !agentReviewing(f) && !f.lead_asked)
                                       || (f.role === "blocked" && !f.lead_asked))
        const n = open.length, y = yours.length
        const text = n === 0 ? (list.length === 1 ? qsTr("1 fix done") : qsTr("%1 fixes done").arg(list.length))
                   : y === n ? (n === 1 ? qsTr("1 fix needs you") : qsTr("%1 fixes need you").arg(n))
                   : (n === 1 ? qsTr("1 fix open") : qsTr("%1 fixes open").arg(n))
                     + (y === 0 ? "" : " · " + (y === 1 ? qsTr("1 needs you") : qsTr("%1 need you").arg(y)))
        return { text: text, open: n, yours: y,
                 first: yours[0] || open.find(f => f.role === "running") || open[0] || list[0] || null }
    }
    // Each open fix with its status, a line each, then how many are done.
    function fixSummaryTip(fixes) {
        const list = fixes || []
        const open = list.filter(f => f.state !== "done" && f.state !== "dropped")
        const lines = open.slice(0, 6).map(f => fixName(f) + " · " + fixStatus(f))
        if (open.length > 6) lines.push(qsTr("and %1 more").arg(open.length - 6))
        const done = list.filter(f => f.state === "done").length
        if (done) lines.push(done === 1 ? qsTr("1 fix done") : qsTr("%1 fixes done").arg(done))
        return lines.join("\n")
    }
    // Every fix on a track, and the station whose drawer lists `fix`.
    function trackFixes(t) { return [].concat(...((t && t.stations) || []).map(s => s.fixes || [])) }
    function stationOfFix(t, fix) {
        return fix ? ((t && t.stations) || []).find(s => (s.fixes || []).some(f => f.id === fix.id)) || null : null
    }
    // What hangs under an item, for its drawer: its fixes and theirs, each
    // with its depth under it. A fix's own `fixes` are only ids: its row's
    // followers, deeper than it, are those.
    function fixesOf(item) {
        const own = (item && item.fixes) || []
        if (own.length === 0 || own.some(f => !!f.id)) return own
        const under = (owners) => {
            for (const o of owners) {
                const list = o.fixes || []
                const at = list.findIndex(f => f.id === item.id)
                if (at < 0) continue
                const base = list[at].depth || 1, out = []
                for (let i = at + 1; i < list.length && (list[i].depth || 1) > base; ++i)
                    out.push(Object.assign({}, list[i], { depth: list[i].depth - base }))
                return out
            }
            return null
        }
        return under([].concat(...tracks.map(t => t.stations || []))) || under(loose)
               || under([].concat(...past.map(r => r.stations || []))) || own.map(id => ({ id: id, title: id }))
    }
    // A fix's tooltip on a track: what it fixes, its state, and when it runs
    // (where it sits in the stack, which its place under that doesn't say).
    function fixTip(station, index, fix) {
        const state = String(fix.status || fix.state || "").split(" · ")[0].toLowerCase()
        const when = state === "done" ? ""
                   : fix.timing ? "\n" + fix.timing
                   : fix.runs_before ? "\n" + qsTr("Runs before %1").arg(fix.runs_before)
                   : "\n" + qsTr("Runs last")
        return qsTr("Fix for %1 · %2").arg(fix.fix_for || stationTitle(station, index)).arg(state) + when + "\n" + fixName(fix)
    }
    // "phase 2"; a fix standing on its own, "the fix q…".
    function stationTitle(s, index) {
        return s.is_fix ? qsTr("the fix %1").arg(s.id) : qsTr("phase %1").arg(s.number || index + 1)
    }
    // The station a click on a compact track's line opens: the first needing
    // you, else the first open phase, else the first open fix.
    function trackPick(t) {
        const st = t.stations || []
        const fixes = [].concat(...st.map(s => s.fixes || []))
        const yours = x => x.role === "review" || x.role === "blocked" || x.role === "stale"
        return st.find(yours) || fixes.find(yours) || st.find(x => x.role !== "done")
               || fixes.find(x => x.role !== "done") || st[0]
    }
    // A status where there's little room: its first part. All of it where that
    // alone would mislead: "Accepted" says what it waits for, and "Blocked" on
    // a question its lead has isn't blocked on you. Its current step says so
    // by itself ("Waiting for the lead's answer"). A worker's own checks keep
    // both parts of their words: "Working" alone would hide the run.
    function briefStatus(item) {
        const all = String(item.status || ""), own = "Working · running its checks"
        if (waitsForBase(item) || (item.lead_asked && !item.step)) return all
        return all.startsWith(own) ? own : all.split(" · ")[0]
    }
    // "<1m", "50m", "2h 19m", as cortlandd says a step's time.
    function stepTime(ms) {
        const m = Math.floor(Math.max(0, ms) / 60000)
        return m < 1 ? qsTr("<1m") : m < 60 ? qsTr("%1m").arg(m)
             : qsTr("%1h %2m").arg(Math.floor(m / 60)).arg(String(m % 60).padStart(2, "0"))
    }
    // Accepted, and its PR waits for its base's: cortlandd's "Accepted · waits for …".
    function waitsForBase(item) { return item.state === "done" && item.role === "waiting" }
    // Open loose items, their fixes counted too; one accepted and shown only
    // for the open fix under it isn't, nor one that waits for its base.
    readonly property int looseOpen: {
        let n = 0
        for (const l of loose)
            for (const i of [l].concat(l.fixes || [])) if (i.state !== "done") ++n
        return n
    }
    // "3 open", "2 open · 1 waiting for a PR", or "1 waiting for a PR" alone.
    readonly property string looseCount: {
        const waiting = loose.filter(waitsForBase).length
        const parts = []
        if (looseOpen > 0 || waiting === 0) parts.push(qsTr("%1 open").arg(looseOpen))
        if (waiting > 0) parts.push(qsTr("%1 waiting for a PR").arg(waiting))
        return parts.join(" · ")
    }
    // An item's fixes as rows, each with the lines drawn beside it: its depth
    // (a fix of a fix hangs under that one; past three deep they
    // share an indent), whether another fix follows at its depth (`more`),
    // the shallower depths whose line runs on past it (`through`), and
    // whether a fix hangs under it (`child`).
    function fixRows(fixes) {
        const list = fixes || []
        const depths = list.map(f => Math.min(3, f.depth || 1))
        const goesOn = (i, depth) => {
            for (let j = i + 1; j < depths.length; ++j) if (depths[j] <= depth) return depths[j] === depth
            return false
        }
        return list.map((f, i) => {
            const through = []
            for (let k = 1; k < depths[i]; ++k) if (goesOn(i, k)) through.push(k)
            return { fix: f, depth: depths[i], more: goesOn(i, depths[i]), through: through,
                     child: i + 1 < depths.length && depths[i + 1] > depths[i] }
        })
    }
    // A fix's status in its row: it hangs under what it fixes, so "Draft ·
    // fix for phase 3" is just "Draft" there (not under another: `moved_up`).
    function fixStatus(fix) {
        const s = String(fix.status || "")
        return fix.depth && !fix.moved_up && fix.state === "draft" ? s.split(" · ")[0] : s
    }
    // The line under a title: its id, its PR's number, then `rest` (a status
    // or a time): "q9z7u · PR #37 · Running · 14m".
    function idLine(item, rest) { return [item.id, item.pr_label, rest].filter(x => x).join(" · ") }
    // An item's id and where it is, for a heading. A card's `where` has the id already.
    function placeOf(item) {
        const id = String((item && item.id) || ""), where = String((item && item.where) || "")
        return where === id || where.startsWith(id + " · ") ? where : [id, where].filter(x => x).join(" · ")
    }
    // Lines that one may take in its column: one more for a running item
    // that recovered, whose status may name its background shells as well.
    function statusLines(item) { return item.state === "running" && item.auto_resumes > 0 ? 4 : 3 }
    function looseFixTip(fix) {
        const owner = itemById(fix.fix_of)
        return qsTr("Fix for %1 · %2").arg(owner ? (owner.fix_label || owner.title) : fix.fix_of).arg(fixStatus(fix)) + "\n" + fixName(fix)
    }
    // Drafts on a track (phases or fixes): its Mark ready marks them all.
    function trackHasDrafts(t) {
        for (const s of (t && t.stations) || []) {
            if (s.state === "draft") return true
            for (const f of (s.fixes || [])) if (f.state === "draft") return true
        }
        return false
    }
    // A fix marked ready moves up to run next (cortlandd's queue::placeFix):
    // say where it went, since nothing else on the track shows the move.
    function markReady(id) {
        changeReady(id, "ready", (res) => {
            const moved = (res && res.moved) || []
            if (moved.length === 0) return
            const m = moved[moved.length - 1]
            say(qsTr("Fix for %1 runs next, before %2").arg(stationName(m.fix_of)).arg(stationName(m.before)), false)
        }, (err) => say(err || qsTr("That didn't work."), true))
    }
    // Move to draft (cortlandd's queue_unready): a hold on a ready item that
    // hasn't started. cortlandd decides against the item and the runner as
    // they are now, so a stale panel's tap is refused with why (its launch
    // won, say), and the item is left as it is.
    function moveToDraft(id) {
        changeReady(id, "draft", () => say(qsTr("%1 is a draft again: it waits until you mark it ready.").arg(id), false),
            (err) => say(qsTr("Couldn't move %1 to draft: %2").arg(id).arg(err || qsTr("it changed meanwhile")), true))
    }
    // Mark ready and Move to draft at work, by item or stack: {what}. The
    // buttons say so from the click until the panel shows what cortlandd
    // made of it; the item itself shows only what cortlandd says it is.
    property var readying: ({})
    function changeReady(id, what, then, failed) {
        if (readying[id] && readying[id].what === what) return  // its buttons say so, disabled
        const work = { what: what }
        const over = () => { if (readying[id] === work) readying = withKey(readying, id, null) }
        readying = withKey(readying, id, work)
        say("", false)
        qm.request({ action: what === "ready" ? "queue_ready" : "queue_unready", id: id }, (ok, res, unanswered) => {
            const err = ok || res === undefined || res === null ? "" : String(res)
            if (!ok && !unanswered) { over(); failed(err); return }
            if (ok) then(res)
            qm.whenCurrent(() => {
                over()
                if (ok) return
                // No answer came: the queue, asked again, says if it was done.
                const t = tracks.find(x => x.stack === id), it = itemById(id)
                if (t ? trackHasDrafts(t) : !it || it.state !== what) failed(err)
            })
        })
    }
    // Whether `item`'s Mark ready or Move to draft is at work, its track's
    // Mark ready included: over as soon as the item shows the new state.
    function readyBusy(item) {
        if (!item || !item.id) return false
        const own = (readying[item.id] || {}).what
        if (item.state === "draft") return own === "ready" || !!(item.stack && readying[item.stack])
        return item.state === "ready" && own === "draft"
    }
    // "phase 2", or "the fix for phase 1" (of a fix, "the fix for the phase 1
    // fix q…"), by its place on its track.
    function stationName(id) {
        for (const t of tracks) {
            const st = t.stations || []
            for (let i = 0; i < st.length; ++i) {
                if (st[i].id === id) return stationTitle(st[i], i)
                for (const f of (st[i].fixes || []))
                    if (f.id === id) return qsTr("the fix for %1").arg(f.fix_for || stationTitle(st[i], i))
            }
        }
        return id
    }
    // Compact stacks shown phase by phase, by stack id.
    property var expanded: ({})
    function toggleExpanded(stack) {
        const e = Object.assign({}, expanded)
        e[stack] = !e[stack]
        expanded = e
    }

    // What an item is done when, as Markdown: the spec's own "Done when" or
    // "How to tell it's done" section if it has one, else its done_when
    // field (a sentence, or "verify": the repository's checks).
    function doneWhenOf(item, detail) {
        const spec = String((detail && detail.spec) || "")
        const lines = spec.split("\n")
        let level = 0, out = [], fence = false
        for (const line of lines) {
            if (/^\s*(```|~~~)/.test(line)) fence = !fence
            const h = fence ? null : /^(#{1,6})\s+(.*?)\s*#*\s*$/.exec(line)
            if (level > 0) {
                if (h && h[1].length <= level) break
                out.push(line)
            } else if (h && /^(done when|how to tell (it'?|it\u2019)s done|definition of done)\b/i.test(h[2])) {
                level = h[1].length
            }
        }
        const section = out.join("\n").trim()
        if (section) return section
        const dw = String((detail && detail.done_when) || (item && item.done_when) || "").trim()
        if (!dw || dw.toLowerCase() === "verify") return qsTr("The repository's checks pass.")
        return dw
    }
    // The checks' result in a line.
    // A pass or failure that isn't cleared (a pass on an earlier commit,
    // a failure) says why, as cortland-ctl queue why does (queueexplain.h).
    // A pass from before attempts were kept isn't known to be an old one.
    function checksUnclear(item) {
        const c = (item && item.checks) || ""
        const e = item && item.checks_explain
        return (c === "pass" || c === "fail") && !!e && !e.cleared && !!e.headline
            && !(c === "pass" && e.status === "pass" && e.current !== false)
    }
    // The one next step is to run the checks again: they didn't come to a
    // result about the work as it is.
    function needsRecheck(item) {
        const e = item && item.checks_explain
        return !!e && !!e.next && e.next.action === "recheck"
    }
    // Nothing says whether the work passes, Recheck possible now or not.
    function uncheckedWork(item) {
        if (needsRecheck(item)) return true
        const e = item && item.checks_explain
        return !!e && (["couldnt_run", "waited", "stale"].includes(e.status) || (e.status === "pass" && e.current === false))
    }
    function recheck(id) {
        act("queue_recheck", id, {}, () => say(qsTr("%1's checks run again.").arg(id), false))
    }
    function checksLine(item) {
        const c = (item && item.checks) || ""
        if (checksUnclear(item)) return item.checks_explain.headline
        if (c === "pass") return qsTr("All checks pass.")
        if (!c) return qsTr("Not checked yet.")
        // Why, in the words cortland-ctl queue why uses (queueexplain.h).
        if (item.checks_explain && item.checks_explain.headline) return item.checks_explain.headline
        return item.checks_detail || qsTr("Checks failed.")
    }
    // The verdict at a glance (QueueVerdict.qml): what the reviewer signed
    // off on, whoever decides next. Green for approved, red for send back.
    function verdictTone(v) {
        if (v === "accept" || v === "follow_ups") return cDone
        if (v === "send_back") return cDanger
        if (v === "needs_you") return cNeeds
        return cSub
    }
    function verdictGlyph(v) {
        if (v === "accept" || v === "follow_ups") return "✓"
        if (v === "send_back") return "✕"
        if (v === "needs_you") return "?"
        return ""
    }
    function verdictHeadline(v) {
        if (v === "accept") return qsTr("Agent approved it")
        if (v === "follow_ups") return qsTr("Agent approved it, with follow-ups added to the queue")
        if (v === "send_back") return qsTr("Agent says send it back")
        if (v === "needs_you") return qsTr("Agent left the call to you")
        return ""
    }
    // Its verdict, once the agent's review is done ("" while it runs).
    function verdict(item) { return item && item.agent_review !== "reviewing" ? (item.verdict || "") : "" }
    // Accept is the filled button unless the reviewer said otherwise, or the
    // work isn't checked.
    function acceptRecommended(item) {
        const v = verdict(item)
        return v !== "send_back" && v !== "needs_you" && !uncheckedWork(item)
    }
    // How it was verified (queueverification.h): the detail's, whole, once
    // that's this item's and of its review; else the list's, its summary and
    // exceptions.
    function verificationOf(item, detail) {
        return (detailIsCurrent(item, detail) && detail.verification) || (item && item.verification) || ({})
    }
    // Its exceptions, less those `told` (text in view beside them) has.
    function exceptionsOf(item, detail, told) {
        return (verificationOf(item, detail).exceptions || []).filter(e => !String(told || "").includes(e))
    }
    // The exception that its checks failed, for its colour.
    function checksAlarm(item, detail) {
        return item && item.checks === "fail" ? (verificationOf(item, detail).exceptions || [])[0] || "" : ""
    }
    // What you're asked of a review that's yours (queueverification.h's
    // reviewAsk), in place of its verdict; null for one that's sent back,
    // whose feedback the verdict's strip has, or isn't yours.
    function askOf(item) {
        const a = item && item.state === "review" && item.ask
        return a && a.kind !== "send_back" ? a : null
    }
    // The verdict its strip shows: none under what you're asked, and "send it
    // back" also where Cortland couldn't act on that.
    function stripVerdict(item) {
        if (askOf(item)) return ""
        return item && item.state === "review" && item.ask ? item.ask.kind : verdict(item)
    }
    // Long texts opened by their link, by surface, item and review: kept here
    // as a refresh makes the cards again.
    property var openTexts: ({})
    function textKey(where, item) { return [where, item.id || "", item.review_round || 0].join(":") }
    function isTextOpen(key) { return !!openTexts[key] }
    function setTextOpen(key, on) { openTexts = withKey(openTexts, key, on) }
    // The verdict's text when it's to act on: feedback, or a call left to you.
    // An approval's sign-off is behind the reviewer's line.
    function verdictToAnswer(item, detail) {
        const v = verdict(item)
        if (askOf(item)) return ""
        return v === "send_back" || v === "needs_you" ? verdictText(item, detail) || (item.ask || {}).full || "" : ""
    }
    // Why checks failed or aren't cleared, and the one next step (queueexplain.h).
    function checksWhy(e) {
        if (!e || e.cleared) return ""
        return (e.reason || "") + ((e.next || {}).action && e.next.action !== "none" ? "\n" + qsTr("Next: %1").arg(e.next.label || e.next.text) : "")
    }
    // The verdict's whole text: its entry in the item's reviews (queue_show),
    // else the line the item keeps.
    function verdictText(item, detail) {
        if (!item || !item.verdict) return ""
        const reviews = (detail && detail.id === item.id && detail.reviews) || []
        // (What its lead did with it comes after it.)
        const given = reviews.filter(r => r.verdict)
        const last = given.length ? given[given.length - 1] : null
        if (last && last.verdict === item.verdict && (!item.review_round || last.round === item.review_round))
            return String(last.text || "")
        return String(item.verdict_text || "")
    }
    // The detail is this item's, and of the review it's in: the list can say
    // there's a new round before the detail follows.
    function detailIsCurrent(item, detail) {
        return !!item && !!detail && detail.id === item.id
            && (detail.review_round === undefined || detail.review_round === (item.review_round || 0))
    }
    // Its lead's escalation of that verdict (queue_show's lead_advice), while
    // it's yours: {text, reply?, at}; null without one.
    function leadAdvice(item, detail) {
        return (item && item.state === "review" && !item.lead_asked && detailIsCurrent(item, detail) && detail.lead_advice) || null
    }
    // What the lead said of the verdict, whole, or why it's yours and not the lead's.
    function leadNote(item, detail) {
        if (!item || item.state !== "review" || item.lead_asked) return ""
        const a = leadAdvice(item, detail)
        return String((a && a.text) || (item.ask || {}).lead || item.lead_note || "").trim()
    }
    // What a review history entry's runner did, in words.
    function reviewActionText(entry) {
        const a = (entry && entry.action) || ""
        if (a === "sent_back") return qsTr("sent back by itself")
        if (a === "accepted") return qsTr("accepted by itself")
        if (a === "for_lead") return qsTr("went to the lead")
        if (a === "lead_sent_back") return qsTr("sent back by the lead")
        if (a === "lead_accepted") return qsTr("accepted by the lead")
        if (a === "lead_escalated") return qsTr("left for you by the lead")
        if (a === "stopped") return qsTr("stopped by you")
        if (a === "fix_accepted") return qsTr("accepted by you")
        return qsTr("left for you")
    }
    // The item's evidence (queue_show's evidence): what its worker saved in
    // its evidence folder to show the work. A sandboxed agent wrote them, so
    // nothing but a video goes to the system's own app (xdg-open would run a
    // .desktop or a script outside the sandbox): a picture opens in the viewer
    // (QueuePictureViewer.qml) with the item's others a key away, the rest in
    // the editor. One that looks like a video (the daemon's kind
    // and the extension) is checked again as it's opened (qm.openEvidenceVideo:
    // not a link, in its folder, a video by its content), else the editor.
    function evidenceImages(detail) { return ((detail && detail.evidence) || []).filter(e => e.kind === "image") }
    function evidenceFiles(detail) { return ((detail && detail.evidence) || []).filter(e => e.kind !== "image") }
    function fileUrl(path) { return "file://" + String(path).split("/").map(encodeURIComponent).join("/") }
    function isVideo(e) {
        return !!e && e.kind === "video" && /\.(mp4|webm|mkv|mov|avi)$/i.test(String(e.path || ""))
    }
    function openEvidence(e) {
        if (!e || !e.path) return
        if (e.kind === "image") {
            const pictures = evidenceImages(detail), at = pictures.findIndex(p => p.path === e.path)
            if (at >= 0) pictureViewer.show(pictures, at)
            return
        }
        if (isVideo(e) && sel && qm.openEvidenceVideo(sel.id, e.path)) return
        view.openFile(e.path)
    }
    // One a claim names (verification's `file`): as it's listed now, or nothing.
    function openEvidenceNamed(detail, name) {
        openEvidence(((detail && detail.evidence) || []).find(e => e.name === name))
    }
    // From the review box: the drawer, open at what it's asked for ("review",
    // "evidence", "report" or "checks").
    function showVerified(what) {
        reviewing = false
        drawer.scrollToVerified(what)
    }

    // A new agent pane in the repository, the default worker ([queue]
    // worker) started with a brief to plan work with the cortland-queue
    // skill; it proposes, and its plan shows here as a preview.
    function planWithAgent() {
        if (!qm.root) return
        view.openAgent(qm.root, qm.planAgentArgv(), qsTr("Plan work"))
    }

    // The queue's words, a line each, for tooltips where they show.
    function termTip(term) {
        switch (term) {
        case "item": return qsTr("An item is one piece of work: a spec one worker does in its own worktree and branch, then you review it.")
        case "phase": return qsTr("A phase is one item in a stack. It starts from the phase before it, and is checked and reviewed on its own.")
        case "stack": return qsTr("A stack is a change split into phases, each building on the one before.")
        case "track": return qsTr("A track is a stack drawn as a line: a station per phase, in the order they run.")
        }
        return ""
    }

    // `directory`: the repository to add to, when this queue isn't on screen
    // (what it last showed can be another's).
    function addItem(directory) {
        qm.request(Object.assign({ action: "queue_template" }, directory ? { cwd: directory } : {}), (ok, res) => {
            if (ok) view.openFile(res.file)
            else view.say(String(res), true)
        })
    }
    function addFix(item) {
        const text = qsTr("Describe the bug found in %1 (%2) and how to tell it's fixed.").arg(item.id).arg(item.title)
        qm.request({ action: "queue_add", fix_of: item.id, text: text }, (ok, res) => {
            if (!ok) { view.say(String(res), true); return }
            view.select(res.id)
            view.openFile(res.file)
        })
    }
    // `drafted`: the item whose agent-drafted answer this is (Ask an agent),
    // logged in its answers as yours, drafted by the agent (`draftedBy`).
    function qmMessage(pane, text, then, drafted, draftedBy) {
        qm.message(pane, text, (ok, res) => {
            if (!ok) { view.say(String(res), true); return }
            view.say(qsTr("Sent to the worker."), false)
            if (then) then(res)
        }, drafted || "", draftedBy || "")
    }
    // The newest reply in a question's drafts (queue_show's `draft`): the one
    // in, or while another is asked for (or came to nothing), the one before.
    function draftReply(draft) {
        if (!draft) return null
        if (draft.state === "in") return draft
        const earlier = draft.earlier || []
        return earlier.length > 0 ? earlier[earlier.length - 1] : null
    }
    // A blocked card's Answer: the drawer's box, from what the card shows, the
    // draft or else the lead's proposed reply (`advice`, null without one).
    function answerCard(id, draft, advice) {
        const reply = draftReply(draft)
        select(id)
        if (reply && reply.text) drawer.answerFrom(id, String(draft.question_at || ""), "draft:" + (reply.at || ""))
        else if (advice) drawer.answerFrom(id, String(advice.question_at || ""), "reply:" + (advice.at || ""))
        else drawer.focusAnswer()
    }
    // "Set up checks →": the repository's verify.toml (a starter when it has
    // none), in the editor.
    function setUpChecks() {
        const file = qm.checksFile()
        if (file) view.openFile(file)
        else view.say(qsTr("Couldn't write .cortland/verify.toml in %1").arg(qm.root), true)
    }
    function toggleRunner() {
        qm.request({ action: runnerOn ? "queue_stop" : "queue_start" }, (ok, res) => {
            if (!ok) view.say(String(res), true)
        })
    }

    // Drag to reorder: `key` ("s:<stack>" or "q:<item>") moves before
    // `beforeKey`, or after the last of its kind when that's empty.
    function moveUnit(key, beforeKey) {
        const keyOf = u => u.stack ? "s:" + u.stack : "q:" + u.item
        const list = units.slice()
        const from = list.findIndex(u => keyOf(u) === key)
        if (from < 0 || key === beforeKey) return
        const moving = list.splice(from, 1)[0]
        let to = list.length
        if (beforeKey) {
            to = list.findIndex(u => keyOf(u) === beforeKey)
            if (to < 0) return
        } else {
            for (let i = list.length - 1; i >= 0; --i)
                if (!!list[i].stack === !!moving.stack) { to = i + 1; break }
        }
        list.splice(to, 0, moving)
        let ids = []
        for (const u of list) ids = ids.concat(u.items || [u.item])
        qm.reorder(ids, (ok, res) => { if (!ok) view.say(String(res), true) })
    }

    Keys.onEscapePressed: (event) => {
        if (drawerOpen || reviewOpen) closeDrawer()
        else event.accepted = false
    }

    // --- pieces ------------------------------------------------------------------------------------
    // The header's runner button and its count (QueueView's header): "Start
    // runner" when it's off, "Pause runner" when it's on.
    // A tap target's handler: it takes the press (ReleaseWithinBounds), so a
    // handler on what's under it (a track line) doesn't also act, and says so.
    // Never put it on a Text: the Text takes the press back and the tap is
    // cancelled. Put the Text in an Item and the handler on the Item.
    component Tap: TapHandler {
        gesturePolicy: TapHandler.ReleaseWithinBounds
        onPressedChanged: view.press(pressed)
    }
    // A blocked card's draft of your answer: the newest reply, and whether
    // another agent is at it. The drawer has the rest, and all of a long one.
    component DraftNote: Column {
        id: note
        property string itemId: ""
        property var draft: null
        readonly property var reply: view.draftReply(draft)
        readonly property bool drafted: !!reply && !!reply.text
        spacing: view.px(8)
        Rectangle {
            objectName: "queueNeedsDraft:" + note.itemId
            visible: note.drafted
            width: parent.width
            height: draftCol.implicitHeight + 2 * draftCol.y
            radius: view.px(8)
            color: view.cLine
            Column {
                id: draftCol
                x: view.px(12); y: view.px(10)
                width: parent.width - 2 * x
                spacing: view.px(6)
                Text {
                    objectName: "queueNeedsDraftBy:" + note.itemId
                    width: parent.width
                    text: note.drafted ? qsTr("Drafted by %1: edit it, then send").arg(drawer.draftByName(note.reply.by)) : ""
                    textFormat: Text.PlainText
                    color: view.cBlocked
                    wrapMode: Text.WordWrap
                    font.pixelSize: view.px(12)
                    font.weight: Font.DemiBold
                }
                Text {
                    objectName: "queueNeedsDraftText:" + note.itemId
                    width: parent.width
                    text: note.drafted ? note.reply.text : ""
                    textFormat: Text.PlainText
                    color: view.cText
                    wrapMode: Text.Wrap
                    maximumLineCount: 10
                    elide: Text.ElideRight
                    lineHeight: 1.15
                    font.pixelSize: view.px(13)
                }
                Text {
                    objectName: "queueNeedsDraftWhy:" + note.itemId
                    visible: note.drafted && !!note.reply.why
                    width: parent.width
                    text: visible ? qsTr("Why: %1").arg(note.reply.why) : ""
                    textFormat: Text.PlainText
                    color: view.cSub
                    wrapMode: Text.Wrap
                    maximumLineCount: 4
                    elide: Text.ElideRight
                    font.pixelSize: view.px(12)
                    font.italic: true
                }
            }
        }
        Text {
            objectName: "queueNeedsDraftYours:" + note.itemId
            visible: !!note.reply && !note.drafted && !!note.reply.yours
            width: parent.width
            text: visible ? qsTr("%1 says it's yours to decide: %2")
                                .arg(drawer.capital(drawer.draftByName(note.reply.by))).arg(note.reply.yours) : ""
            textFormat: Text.PlainText
            color: view.cText
            wrapMode: Text.Wrap
            maximumLineCount: 6
            elide: Text.ElideRight
            lineHeight: 1.15
            font.pixelSize: view.px(12)
        }
        Text {
            objectName: "queueNeedsDraftState:" + note.itemId
            visible: !!note.draft && note.draft.state !== "in"
            width: parent.width
            text: !visible ? ""
                  : note.draft.state === "asking" ? qsTr("Asked %1 to draft an answer").arg(drawer.draftByName(note.draft.by))
                  : qsTr("%1's pane closed with no draft").arg(drawer.capital(drawer.draftByName(note.draft.by)))
            textFormat: Text.PlainText
            color: view.cSub
            wrapMode: Text.WordWrap
            font.pixelSize: view.px(12)
        }
    }
    // Mark ready on a draft in the tracks list (a station, a fix, a loose
    // item), so you can switch drafts on without opening each drawer. Start
    // runner stays its own button: Mark ready only lets the runner take it.
    // On a ready item that hasn't started (cortlandd's `unready`), the same
    // place holds Move to draft: it waits as a draft again, and Mark ready
    // lifts the hold.
    component ReadyButton: QueueButton {
        property var item: ({})
        readonly property bool hold: item.state === "ready" && !!item.unready
        objectName: (hold ? "queueUnready:" : "queueReady:") + (item.id || "")
        qv: view
        line: view.cRule; edge: view.cEdge
        shown: item.state === "draft" || hold
        size: 24
        pending: view.readyBusy(item)
        reserveText: hold ? qsTr("Move to draft") : qsTr("Mark ready")
        text: pending ? (hold ? qsTr("Moving\u2026") : qsTr("Marking\u2026")) : reserveText
        onClicked: hold ? view.moveToDraft(item.id) : view.markReady(item.id)
        ToolTip.visible: hovered
        ToolTip.delay: 600
        ToolTip.text: hold ? qsTr("Hold it: back to draft before it starts. The runner and other items go on")
                           : qsTr("Let the runner take it (Start runner starts it)")
    }
    // Recheck on a review card.
    component RecheckButton: QueueButton {
        property var item: ({})
        qv: view
        text: qsTr("Recheck"); size: 32
        onClicked: view.recheck(item.id)
        ToolTip.visible: hovered
        ToolTip.delay: 600
        ToolTip.text: qsTr("Run every check again on the worktree as it is. Only a full pass clears a failure.")
    }
    component RunnerPill: QueueButton {
        objectName: "queueRunnerButton"
        qv: view
        line: view.cRule; edge: view.cEdge
        anchors.verticalCenter: parent ? parent.verticalCenter : undefined
        primary: !view.runnerOn
        fill: view.cRunning
        size: view.narrow ? 34 : 36
        glyph: view.runnerOn ? "pause" : "play"
        text: view.runnerOn ? qsTr("Pause runner") : qsTr("Start runner")
        onClicked: view.toggleRunner()
        ToolTip.visible: hovered
        ToolTip.delay: 600
        ToolTip.text: view.runnerOn ? qsTr("Pause: nothing new starts; workers at work carry on")
                                    : qsTr("Start ready items, up to %1 at once").arg(view.status.max_running || 2)
    }
    // What holds a slot, by state (blocked and checking ones count towards
    // max too). `always`: "0 running" too.
    function runningText(always) {
        const parts = []
        if (counts.running || always) parts.push(qsTr("%1 running").arg(counts.running || 0))
        if (counts.blocked) parts.push(qsTr("%1 blocked").arg(counts.blocked))
        if (counts.checking) parts.push(qsTr("%1 checking").arg(counts.checking))
        return parts.join(" · ")
    }
    component RunningCount: Text {
        anchors.verticalCenter: parent ? parent.verticalCenter : undefined
        text: view.runningText(true) + " · " + qsTr("max %1").arg(view.status.max_running || config.queueMaxRunning)
        color: view.cSub
        font.pixelSize: view.px(view.narrow ? 12 : 13)
    }

    component SectionTitle: Text {
        id: sectionTitle
        property string tip: ""  // a term's line (termTip), on hover
        HoverHandler { id: sectionHover; enabled: sectionTitle.tip.length > 0 }
        ToolTip.visible: sectionHover.hovered
        ToolTip.delay: 600
        ToolTip.text: tip
        color: view.cSub
        font.pixelSize: view.px(12)
        font.weight: Font.DemiBold
        font.letterSpacing: view.px(12) * 0.08
        font.capitalization: Font.AllUppercase
    }

    // A quiet note on a card: a dot (or the info icon) and a line, the mock's
    // "Runner paused" and "No checks set up" notes.
    component Note: Rectangle {
        id: note
        property color dot: view.cMuted
        property bool info: false
        property string text
        property string tip: ""  // the longer explanation, on hover
        HoverHandler { id: noteHover; enabled: note.tip.length > 0 }
        ToolTip.visible: noteHover.hovered
        ToolTip.delay: 600
        ToolTip.text: tip
        default property alias extra: noteCol.data
        width: parent ? parent.width : 0
        height: noteCol.implicitHeight + 2 * view.px(11)
        radius: view.px(10)
        color: view.cNote
        Item {
            id: noteMark
            x: view.px(12)
            y: view.px(11)
            width: view.px(note.info ? 16 : 7)
            height: view.px(18)
            Rectangle {
                visible: !note.info
                anchors.verticalCenter: parent.verticalCenter
                width: view.px(7); height: width; radius: width / 2
                color: note.dot
            }
            Rectangle {  // the info icon: a ring with an i
                visible: note.info
                anchors.verticalCenter: parent.verticalCenter
                width: view.px(14); height: width; radius: width / 2
                color: "transparent"
                border.width: 1.5
                border.color: view.cSub
                Rectangle { x: (parent.width - width) / 2; y: parent.height * 0.25; width: 1.5; height: 1.5; color: view.cSub }
                Rectangle { x: (parent.width - width) / 2; y: parent.height * 0.42; width: 1.5; height: parent.height * 0.34; color: view.cSub }
            }
        }
        Column {
            id: noteCol
            x: noteMark.x + noteMark.width + view.px(10)
            y: view.px(11)
            width: note.width - x - view.px(14)
            spacing: view.px(4)
            Text {
                width: parent.width
                text: note.text
                textFormat: Text.StyledText
                wrapMode: Text.WordWrap
                lineHeight: 1.15
                color: view.cSub
                font.pixelSize: view.px(12)
            }
        }
    }
    // The repository has no checks: say what that means, once, and offer
    // to set them up.
    component ChecksNote: Note {
        objectName: "queueChecksNote"
        info: true
        text: "<font color='" + view.cText + "'>" + qsTr("No checks set up") + "</font>"
        tip: qsTr("Results come back with the worker's report only.")
        // Its handlers on an Item around the Text (as every tappable text here).
        Item {
            objectName: "queueSetUpChecks"
            width: Math.min(setUpText.implicitWidth, parent.width)
            height: setUpText.implicitHeight
            Text {
                id: setUpText
                width: parent.width
                wrapMode: Text.Wrap
                text: qsTr("Set up checks →")
                color: setUpHover.hovered ? appTheme.foreground : view.cRunning
                font.pixelSize: view.px(12)
                font.weight: Font.Medium
            }
            HoverHandler { id: setUpHover; cursorShape: Qt.PointingHandCursor }
            Tap { onTapped: view.setUpChecks() }
            ToolTip.visible: setUpHover.hovered
            ToolTip.delay: 600
            ToolTip.text: qsTr("Open .cortland/verify.toml (a starter if there's none) to list the commands that check work")
        }
    }
    function esc(t) { return String(t).replace(/&/g, "&amp;").replace(/</g, "&lt;") }

    // A station's dot: filled (done, running), a ring with a halo (review,
    // blocked, stale), a ring (ready, waiting) or a dashed ring (draft).
    component Dot: Item {
        id: dot
        property string role: "waiting"
        property string kind: "ring"
        property bool strong: false  // ready (not waiting): the brighter ring
        property real scaleBy: 1
        readonly property color c: view.tone(role)
        readonly property real core: (kind === "filled" ? 14 : kind === "halo" ? 16 : 14) * scaleBy
        implicitWidth: 22 * scaleBy
        implicitHeight: 22 * scaleBy

        Rectangle {  // running: a soft pulse around it
            id: pulse
            visible: dot.role === "running"
            anchors.centerIn: parent
            width: dot.core
            height: width
            radius: width / 2
            color: dot.c
            opacity: 0.55
            SequentialAnimation {
                running: pulse.visible && view.visible
                loops: Animation.Infinite
                ParallelAnimation {
                    NumberAnimation { target: pulse; property: "width"; from: dot.core; to: dot.core + 14 * dot.scaleBy; duration: 900; easing.type: Easing.InOutSine }
                    NumberAnimation { target: pulse; property: "opacity"; from: 0.55; to: 0; duration: 900; easing.type: Easing.InOutSine }
                }
                ParallelAnimation {
                    NumberAnimation { target: pulse; property: "width"; from: dot.core + 14 * dot.scaleBy; to: dot.core; duration: 900; easing.type: Easing.InOutSine }
                    NumberAnimation { target: pulse; property: "opacity"; from: 0; to: 0.55; duration: 900; easing.type: Easing.InOutSine }
                }
            }
        }
        Rectangle {  // the halo
            visible: dot.kind === "halo"
            anchors.centerIn: parent
            width: dot.core + 10 * dot.scaleBy
            height: width
            radius: width / 2
            color: Qt.rgba(dot.c.r, dot.c.g, dot.c.b, 0.16)
        }
        Rectangle {
            visible: dot.kind !== "dashed"
            anchors.centerIn: parent
            width: dot.core
            height: width
            radius: width / 2
            color: dot.kind === "filled" ? dot.c : "transparent"
            border.width: dot.kind === "halo" ? 3 * dot.scaleBy : dot.kind === "ring" ? 2 * dot.scaleBy : 0
            border.color: dot.kind === "ring" && !dot.strong ? view.cMuted : dot.c
        }
        Canvas {  // a draft: a dashed ring, drawn as short arcs
            id: dashes
            visible: dot.kind === "dashed"
            anchors.centerIn: parent
            width: Math.ceil(dot.core) + 2
            height: width
            readonly property color stroke: view.cMuted
            onStrokeChanged: requestPaint()
            onWidthChanged: requestPaint()
            onPaint: {
                const c = getContext("2d")
                c.reset()
                c.strokeStyle = stroke
                c.lineWidth = 2 * dot.scaleBy
                const r = dot.core / 2 - dot.scaleBy
                const n = 8
                for (let i = 0; i < n; ++i) {
                    const a0 = (i / n) * 2 * Math.PI
                    c.beginPath()
                    c.arc(width / 2, height / 2, r, a0, a0 + (2 * Math.PI / n) * 0.55)
                    c.stroke()
                }
            }
        }
    }

    // The fix spur: a dashed corner from the station down to the fix.
    component Spur: Shape {
        width: 14
        height: 14
        preferredRendererType: Shape.CurveRenderer
        ShapePath {
            strokeColor: view.cMuted
            strokeWidth: 1.5
            fillColor: "transparent"
            strokeStyle: ShapePath.DashLine
            dashPattern: [2, 2]
            startX: 0.75; startY: 0
            PathLine { x: 0.75; y: 4.5 }
            PathArc { x: 9.75; y: 13.25; radiusX: 9; radiusY: 9; direction: PathArc.Counterclockwise }
            PathLine { x: 14; y: 13.25 }
        }
    }

    // The dashed lines beside a fix's row (one of fixRows): its own corner
    // from the line down its owner's dot, and the lines that run on past it
    // or start at its dot for a fix under it, so a fix always connects up.
    component FixLines: Item {
        id: lines
        property var row: ({ depth: 1, more: false, through: [], child: false })
        property real x0: 0      // the first depth's line: its owner's dot's middle
        property real step: 22   // from one depth to the next
        property real dotY: 0    // the middle of this row's dot
        property real dotR: 6    // room left around the dot
        property real lead: 0    // how far above the row its line starts
        function lineX(depth) { return x0 + (depth - 1) * step - 0.75 }
        Repeater {
            model: {
                const out = lines.row.through.map(d => ({ x: lines.lineX(d), from: 0, to: lines.height }))
                if (lines.row.more) out.push({ x: lines.lineX(lines.row.depth), from: -lines.lead, to: lines.height })
                if (lines.row.child)
                    out.push({ x: lines.lineX(lines.row.depth + 1), from: lines.dotY + lines.dotR, to: lines.height })
                return out
            }
            delegate: DashLine { required property var modelData; x: modelData.x; y: modelData.from; height: modelData.to - modelData.from }
        }
        Shape {
            id: corner
            objectName: "queueFixCorner"
            // With a line running on, only the turn off it.
            readonly property real from: lines.row.more ? lines.dotY - 9 : -lines.lead
            x: lines.lineX(lines.row.depth)
            y: from
            width: lines.step - lines.dotR
            height: lines.dotY - from + 0.75
            preferredRendererType: Shape.CurveRenderer
            ShapePath {
                strokeColor: view.cMuted
                strokeWidth: 1.5
                fillColor: "transparent"
                strokeStyle: ShapePath.DashLine
                dashPattern: [2, 2]
                startX: 0.75; startY: 0
                PathLine { x: 0.75; y: Math.max(0, corner.height - 9.75) }
                PathArc { x: 9.75; y: corner.height - 0.75; radiusX: 9; radiusY: 9; direction: PathArc.Counterclockwise }
                PathLine { x: corner.width; y: corner.height - 0.75 }
            }
        }
    }
    // An item's (or a compact track's) fixes in the sidebar, as one line: a
    // dot and "2 fixes open", in colour when one needs you. A tap opens
    // `opens`, the item they're under: its drawer lists each.
    component FixBadge: Item {
        id: badge
        property var fixes: []
        property string opens: ""
        property string of: ""  // what the tap opens, for the tooltip
        property real maxWidth: Infinity
        readonly property var sum: view.fixSummary(fixes)
        visible: fixes.length > 0
        width: Math.max(0, Math.min(maxWidth, badgeText.x + badgeText.implicitWidth + view.px(4)))
        height: view.px(22)
        Dot {
            id: badgeDot
            anchors.verticalCenter: parent.verticalCenter
            role: badge.sum.first ? badge.sum.first.role || "waiting" : "waiting"
            kind: badge.sum.first ? badge.sum.first.dot || "ring" : "ring"
            scaleBy: 0.5
        }
        Text {
            id: badgeText
            objectName: badge.objectName ? badge.objectName + ":text" : ""
            x: badgeDot.width + view.px(6)
            width: badge.width - x
            anchors.verticalCenter: parent.verticalCenter
            text: badge.sum.text
            elide: Text.ElideRight
            color: badge.sum.yours > 0 ? view.tone(badge.sum.first.role) : badgeHover.hovered ? view.cText : view.cSub
            font.pixelSize: view.px(11)
            font.underline: badgeHover.hovered
        }
        Accessible.role: Accessible.Button
        Accessible.name: badge.sum.text
        Accessible.onPressAction: view.select(badge.opens)
        HoverHandler { id: badgeHover; cursorShape: Qt.PointingHandCursor }
        Tap { onTapped: view.select(badge.opens) }
        ToolTip.visible: badgeHover.hovered
        ToolTip.delay: 300
        ToolTip.text: view.fixSummaryTip(badge.fixes) + (badge.of ? "\n" + qsTr("Opens %1").arg(badge.of) : "")
    }
    // A track's Lead line, for the lead of its first unfinished item.
    component TrackLead: QueueLeadLine {
        property var of: null
        objectName: of ? "queueTrackLead:" + of.stack : ""
        qv: view
        leadPane: (of && of.lead_pane) || null
        target: ({ id: of ? of.stack : "", stack: of ? of.stack : "", lead: leadPane ? leadPane.pane : "" })
    }
    component DashLine: Shape {
        id: dash
        width: 1.5
        preferredRendererType: Shape.CurveRenderer
        ShapePath {
            strokeColor: view.cMuted
            strokeWidth: 1.5
            fillColor: "transparent"
            strokeStyle: ShapePath.DashLine
            dashPattern: [2, 2]
            startX: 0.75; startY: 0
            PathLine { x: 0.75; y: dash.height }
        }
    }

    // A Needs you card, for `n` (one of queue::panelView's needs). Its first line
    // starts with its repository on the page.
    component NeedsCard: Rectangle {
        id: card
        property var n: ({})
        readonly property bool agentAtWork: n.role === "stack_ready"
            && view.agentAtWork(view.agentLine((qm.fixes || {})[n.id], n.next), n.next)
        readonly property color t: agentAtWork ? view.cRunning : view.tone(n.role)
        height: cardCol.implicitHeight + 2 * cardCol.y
        radius: view.px(14)
        color: view.cCard
        border.width: 1
        border.color: view.selected === n.id ? t : view.cLine
        // Cortland's unsent message on an item that is also under
        // agent review or with the lead: its role is review or
        // blocked, but it's the Unsent card, so the drawer and no
        // review/blocked/stale actions.
        readonly property bool unsent: n.kind === "Unsent"
        // Stopped at its time limit, and Resume can carry it on.
        readonly property bool timedOut: n.role === "review" && !unsent && !!n.timed_out && view.canResume(n)
        readonly property var draft: (n.role === "blocked" && !unsent && qm.drafts && qm.drafts[n.id]) || null
        // The lead's advice, when it proposes a reply and no
        // draft has text: what the card shows is what Answer
        // puts in the box.
        readonly property var leadReply: {
            const a = (n.role === "blocked" && !unsent && qm.advice && qm.advice[n.id]) || null
            const drafted = view.draftReply(draft)
            return a && a.reply && !(drafted && drafted.text) ? a : null
        }
        // What you're asked of it (a review that's yours to decide).
        readonly property var ask: unsent ? null : view.askOf(n)
        // A review's card: nothing on it is cut short without a link to all of it.
        readonly property bool whole: n.role === "review" && !unsent && !!n.ask
        readonly property bool recheckable: n.role === "review" && !unsent && view.needsRecheck(n)
        function open() { view.openCard(n) }
        objectName: "queueNeedsCard:" + n.id
        // Its PR is open with everything accepted: the PR, one line
        // on how it does, and what to do. The rest is the drawer's.
        readonly property bool prOpen: !!n.next && n.next.status === "published"
        // Anywhere on a review or ready/held card (buttons keep their own taps).
        readonly property bool cardClickable: (card.n.role === "review" && !card.unsent)
                                              || card.n.role === "stack_ready" || card.n.role === "stack_held"
        HoverHandler { enabled: card.cardClickable; cursorShape: Qt.PointingHandCursor }
        // Not while its button is at work: it's disabled then, so a double
        // click's second one lands here, and the drawer would cover the card.
        Tap { enabled: card.cardClickable && !view.prBusy(card.n.id); onTapped: card.open() }
        Column {
            id: cardCol
            x: view.px(view.narrow ? 14 : 18)
            y: view.px(view.narrow ? 12 : 16)
            width: parent.width - 2 * x
            spacing: view.px(10)
            Row {
                spacing: view.px(8)
                width: parent.width
                Rectangle {
                    y: (cardWhere.height / Math.max(1, cardWhere.lineCount) - height) / 2
                    width: view.px(7); height: width; radius: width / 2
                    color: card.t
                }
                Text {
                    id: cardWhere
                    objectName: "queueNeedsWhere:" + card.n.id
                    width: parent.width - view.px(15)
                    elide: Text.ElideRight
                    // A held stack's says what waits for you, last: whole.
                    wrapMode: card.n.role === "stack_held" || card.whole ? Text.Wrap : Text.NoWrap
                    maximumLineCount: card.whole ? 100000 : card.n.role === "stack_held" ? 2 : 1
                    textFormat: Text.StyledText
                    text: (view.repoLabel ? view.esc(view.repoLabel) + " · " : "") + card.n.kind + "<font color='" + view.cSub + "'> · "
                          + String(card.n.where).replace(/&/g, "&amp;").replace(/</g, "&lt;") + "</font>"
                    color: card.t
                    font.pixelSize: view.px(12)
                    font.weight: Font.Medium
                }
            }
            Item {
                width: parent.width
                height: cardTitle.implicitHeight
                Text {
                    id: cardTitle
                    width: parent.width
                    text: view.titleOf(card.n)
                    textFormat: Text.PlainText
                    color: view.cText
                    wrapMode: Text.Wrap
                    lineHeight: 1.1
                    font.pixelSize: view.px(view.narrow ? 14 : 15)
                    font.weight: Font.DemiBold
                }
                HoverHandler { cursorShape: Qt.PointingHandCursor }
                Tap { onTapped: card.open() }
            }
            Text {
                objectName: "queueNeedsStatus:" + card.n.id
                width: parent.width
                visible: card.whole && text.length > 0
                text: card.n.headline || ""
                color: card.t
                wrapMode: Text.Wrap
                font.pixelSize: view.px(12)
            }
            // First what to do; how it was verified is under it.
            QueueAsk {
                objectName: "queueNeedsAsk:" + card.n.id
                width: parent.width
                qv: view
                compact: true
                ask: card.ask
                openKey: view.textKey("card", card.n)
                onPicturesTapped: view.select(card.n.id)
            }
            Text {
                objectName: "queueNeedsMeta:" + card.n.id
                width: parent.width
                visible: text.length > 0
                // Less the headline it ends with: QueueNext has that
                // below, in its colour.
                readonly property string told: card.n.next ? " · " + card.n.next.headline : ""
                readonly property string meta: card.n.meta || ""
                text: told && meta.endsWith(told) ? meta.slice(0, -told.length) : meta
                color: view.cSub
                wrapMode: Text.Wrap
                maximumLineCount: card.whole ? 100000 : 3
                elide: Text.ElideRight
                lineHeight: 1.15
                font.pixelSize: view.px(12)
            }
            // The answer the lead proposes to its question.
            QueueVerdict {
                objectName: "queueNeedsLeadReply:" + card.n.id
                width: parent.width
                qv: view
                compact: true
                headline: card.leadReply ? qsTr("The lead proposes an answer") : ""
                tone: view.cBlocked
                glyph: "→"
                signoff: card.leadReply ? card.leadReply.reply : ""
            }
            // An agent's draft of your answer to its question.
            Loader {
                width: parent.width
                visible: active
                active: !!card.draft
                sourceComponent: DraftNote { itemId: card.n.id; draft: card.draft }
            }
            // Checks not cleared (failing, or a pass on an earlier
            // commit): why, and the one next step, as the drawer
            // and cortland-ctl queue why say them.
            Text {
                objectName: "queueNeedsChecksWhy:" + card.n.id
                width: parent.width
                visible: text.length > 0
                text: view.checksWhy(card.n.checks_explain)
                color: view.cText
                wrapMode: Text.WordWrap
                maximumLineCount: card.whole ? 100000 : 4
                elide: Text.ElideRight
                lineHeight: 1.15
                font.pixelSize: view.px(12)
            }
            // What else needs a look before it's accepted.
            QueueExceptions {
                objectName: "queueNeedsExceptions:" + card.n.id
                width: parent.width
                qv: view
                whole: card.whole
                exceptions: card.n.role === "review" && !card.unsent
                            ? (card.n.exceptions || []).filter(e => !(String(card.n.signoff || "") + "\n" + ((card.n.ask || {}).full || "")).includes(e)) : []
            }
            // The reviewer's verdict, in its colour, with
            // its feedback or why it's yours.
            QueueVerdict {
                objectName: "queueNeedsVerdict:" + card.n.id
                width: parent.width
                qv: view
                compact: true
                verdict: card.ask ? "" : card.unsent ? card.n.verdict || "" : view.stripVerdict(card.n)
                signoff: (card.n.ask || {}).full || card.n.signoff || ""
                more: qsTr("Read the full review")
                openKey: view.textKey("card", card.n)
            }
            // What its lead said of that verdict, or why the
            // lead didn't decide it.
            QueueVerdict {
                objectName: "queueNeedsLeadNote:" + card.n.id
                width: parent.width
                qv: view
                compact: true
                headline: card.n.role === "review" && card.n.lead_note ? qsTr("From its lead") : ""
                tone: view.cBlocked
                glyph: "→"
                signoff: (card.n.ask || {}).lead || card.n.lead_note || ""
                more: qsTr("Read the full note")
                openKey: view.textKey("card-lead", card.n)
            }
            // Stack ready: the branch for one PR, each phase
            // with its exceptions, and the fix items with their state.
            Column {
                objectName: "queueStackReady:" + card.n.id
                visible: card.n.role === "stack_ready"
                readonly property var r: card.n.ready || ({})
                width: parent.width
                spacing: view.px(6)
                Text {
                    objectName: "queueStackBranch:" + card.n.id
                    width: parent.width
                    visible: !card.prOpen  // its PR's line has it
                    text: parent.r.branch || ""
                    color: view.cText
                    font.family: view.mono
                    font.pixelSize: view.px(12)
                    elide: Text.ElideMiddle
                }
                Text {
                    objectName: "queueStackBase:" + card.n.id
                    width: parent.width
                    wrapMode: Text.WordWrap
                    readonly property string onto: parent.r.pr_base || parent.r.base || qm.defaultBranch
                    // "Not on a PR yet · onto …" below says it.
                    readonly property bool told: !!card.n.next && card.n.next.status === "not_published"
                                                 && card.n.next.onto === onto
                    visible: text.length > 0 && !card.prOpen
                    text: [told ? "" : qsTr("onto %1").arg(onto), parent.r.behind_text || "",
                           parent.r.diff || ""].filter(x => x).join(" · ")
                    color: view.cSub
                    font.pixelSize: view.px(12)
                }
                // Where Open PR can't aim yet (the base isn't on
                // origin: what it waits for), or why it goes onto
                // the default branch (the base merged there).
                Text {
                    objectName: "queueStackPrBase:" + card.n.id
                    width: parent.width
                    visible: text.length > 0 && !card.prOpen
                    text: parent.r.pr_waits || parent.r.pr_note || ""
                    color: parent.r.pr_waits || parent.r.pr_rebase ? view.cBlocked : view.cSub
                    wrapMode: Text.WordWrap
                    maximumLineCount: view.narrow ? 2 : 100
                    elide: Text.ElideRight
                    font.pixelSize: view.px(12)
                    HoverHandler { id: prBaseHover }
                    ToolTip.visible: prBaseHover.hovered && truncated
                    ToolTip.delay: 600
                    ToolTip.text: text
                }
                // Open PR used already: its PR, a tap opens it.
                Item {  // a Tap right on a Text in a Flickable never fires
                    width: parent.width
                    height: prOpened.implicitHeight
                    visible: prOpened.text.length > 0 && !card.n.next
                    Text {
                        id: prOpened
                        objectName: "queueStackPrOpened:" + card.n.id
                        width: parent.width
                        text: view.prOpenedText(card.n.ready)
                        color: (card.n.ready || {}).pr_current ? view.cDone : view.cBlocked
                        wrapMode: Text.WordWrap
                        font.pixelSize: view.px(12)
                        font.weight: Font.Medium
                    }
                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                    Tap { onTapped: Qt.openUrlExternally(card.n.ready.pr_url) }
                }
                // Where its accepted work stands, from the integration
                // view: the PR (a tap opens it), the headline, why,
                // what remains, and why no update is offered.
                QueueNext {
                    objectName: "queueStackNext:" + card.n.id
                    width: parent.width
                    visible: !!card.n.next
                    qv: view
                    unit: card.n.id
                    next: card.n.next || null
                    card: true
                    atTarget: !!card.n.at_target
                    brief: view.narrow
                }
                // What every phase needs a look for, once.
                QueueExceptions {
                    objectName: "queueStackExceptions:" + card.n.id
                    width: parent.width
                    qv: view
                    exceptions: card.n.role === "stack_ready" ? (card.n.ready.exceptions || []) : []
                }
                // Each phase in a line, its exceptions under it (a tap
                // opens its drawer), and the fixes. In the sidebar the
                // line above counts them, and only exceptions show.
                Repeater {
                    model: card.n.role === "stack_ready" ? (card.n.ready.phases || []) : []
                    delegate: Column {
                        id: phase
                        required property var modelData
                        required property int index
                        readonly property bool named: !view.narrow && !card.prOpen
                        width: parent.width
                        spacing: 2
                        Text {
                            objectName: "queueStackPhase:" + phase.modelData.id
                            width: parent.width
                            visible: phase.named
                            text: view.phaseLine(phase.modelData)
                            color: view.cText
                            elide: Text.ElideRight
                            font.pixelSize: view.px(12)
                            font.weight: Font.Medium
                        }
                        QueueExceptions {
                            objectName: "queueStackPhaseExceptions:" + phase.modelData.id
                            width: parent.width
                            qv: view
                            prefix: phase.named || card.n.loose ? "" : qsTr("Phase %1: ").arg(phase.index + 1)
                            exceptions: phase.modelData.exceptions || []
                            links: true
                            onTapped: view.select(phase.modelData.id)
                        }
                    }
                }
                Repeater {
                    model: card.n.role === "stack_ready" ? (card.n.ready.fixes || []).filter(f => !(view.narrow || card.prOpen) || f.open) : []
                    delegate: Text {
                        required property var modelData
                        objectName: "queueStackFix:" + modelData.id
                        width: parent.width
                        text: view.fixLine(modelData)
                        // An open fix: the stack isn't really finished.
                        color: modelData.open ? view.cBlocked : view.cSub
                        wrapMode: Text.WordWrap
                        font.pixelSize: view.px(12)
                    }
                }
                // A fix accepted with uncommitted changes, left in its
                // worktree: that work isn't on the branch. A tap
                // opens its drawer.
                Repeater {
                    model: card.n.role === "stack_ready" ? (card.n.ready.uncommitted || []).filter(u => !told || !phases.some(p => p.id === u.id)) : []
                    readonly property var phases: (card.n.ready || {}).phases || []
                    // The phases' are among their exceptions (not from an older cortlandd).
                    readonly property bool told: !!(card.n.ready || {}).exceptions || phases.some(p => !!p.exceptions)
                    delegate: Item {
                        id: leftLine
                        required property var modelData
                        width: parent.width
                        height: leftText.implicitHeight
                        Text {
                            id: leftText
                            objectName: "queueStackUncommitted:" + leftLine.modelData.id
                            width: parent.width
                            text: qsTr("%1: uncommitted changes").arg(leftLine.modelData.label)
                            color: view.cBlocked
                            wrapMode: Text.WordWrap
                            font.pixelSize: view.px(12)
                        }
                        HoverHandler { id: leftHover; cursorShape: Qt.PointingHandCursor }
                        Tap { onTapped: view.select(leftLine.modelData.id) }
                        ToolTip.visible: leftHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Left in its worktree when it was accepted, so not on this branch")
                    }
                }
            }
            // Stack not ready (or a loose item, Not ready for PR):
            // all accepted, but held by draft fixes nobody marked
            // ready. Its phases, PR and evidence show; each draft
            // has its id, why it holds it, and Mark ready or Drop
            // (a second click drops it).
            // Nothing here publishes.
            Column {
                id: heldCol
                objectName: "queueStackHeld:" + card.n.id
                visible: card.n.role === "stack_held"
                readonly property var h: card.n.held || ({})
                property string confirmDrop: ""
                Timer { id: heldDropLapse; interval: 4000; onTriggered: heldCol.confirmDrop = "" }
                width: parent.width
                spacing: view.px(6)
                Text {
                    objectName: "queueStackHeldWhy:" + card.n.id
                    width: parent.width
                    text: qsTr("Accept or drop each fix first")
                    color: view.cText
                    wrapMode: Text.Wrap
                    font.pixelSize: view.px(12)
                    HoverHandler { id: heldWhyHover }
                    ToolTip.visible: heldWhyHover.hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Open PR and Update PR wait until every fix is accepted or dropped. An open PR stays as it is until then.")
                }
                Item {  // a Tap right on a Text in a Flickable never fires
                    width: parent.width
                    height: heldPr.implicitHeight
                    visible: !!heldCol.h.pr_url
                    Text {
                        id: heldPr
                        objectName: "queueStackHeldPr:" + card.n.id
                        width: parent.width
                        text: (card.n.pr_state === "MERGED" ? qsTr("%1 was merged")
                               : card.n.pr_state === "CLOSED" ? qsTr("%1 was closed")
                               : qsTr("%1 is open"))
                              .arg(heldCol.h.pr_number ? qsTr("PR #%1").arg(heldCol.h.pr_number) : qsTr("Its PR"))
                        color: view.cSub
                        wrapMode: Text.Wrap
                        font.pixelSize: view.px(12)
                        font.weight: Font.Medium
                    }
                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                    Tap { onTapped: Qt.openUrlExternally(heldCol.h.pr_url) }
                }
                Repeater {
                    model: card.n.role === "stack_held" && !view.narrow ? (heldCol.h.phases || []) : []
                    delegate: Text {
                        required property var modelData
                        objectName: "queueStackHeldPhase:" + modelData.id
                        width: parent.width
                        text: view.phaseLine(modelData)
                        color: view.cSub
                        elide: Text.ElideRight
                        font.pixelSize: view.px(12)
                    }
                }
                Repeater {
                    model: card.n.role === "stack_held" ? (card.n.drafts || []) : []
                    delegate: Column {
                        id: draftRow
                        required property var modelData
                        objectName: "queueStackHeldDraft:" + modelData.id
                        width: parent.width
                        spacing: view.px(4)
                        topPadding: view.px(4)
                        Item {  // a Tap right on a Text in a Flickable never fires
                            width: parent.width
                            height: heldTitle.implicitHeight
                            Text {
                                id: heldTitle
                                objectName: "queueStackHeldTitle:" + draftRow.modelData.id
                                width: parent.width
                                // Its id, then what it fixes ("Fix: …" once).
                                text: draftRow.modelData.id + " · " + view.fixHeading(draftRow.modelData)
                                textFormat: Text.PlainText
                                color: view.cNeeds
                                wrapMode: Text.Wrap
                                font.pixelSize: view.px(12)
                                font.weight: Font.Medium
                            }
                            HoverHandler { id: heldHover; cursorShape: Qt.PointingHandCursor }
                            Tap { onTapped: view.select(draftRow.modelData.id) }
                            ToolTip.visible: heldHover.hovered && view.narrow
                            ToolTip.delay: 600
                            ToolTip.text: draftRow.modelData.reason || ""
                        }
                        Text {
                            objectName: "queueStackHeldReason:" + draftRow.modelData.id
                            width: parent.width
                            visible: !view.narrow && text.length > 0  // there, on hover
                            text: draftRow.modelData.reason || ""
                            color: view.cSub
                            wrapMode: Text.Wrap
                            font.pixelSize: view.px(12)
                        }
                        Text {  // when it would run
                            objectName: "queueStackHeldTiming:" + draftRow.modelData.id
                            width: parent.width
                            visible: text.length > 0
                            text: draftRow.modelData.timing || ""
                            textFormat: Text.PlainText
                            color: view.cText
                            wrapMode: Text.Wrap
                            font.pixelSize: view.px(12)
                        }
                        Flow {
                            width: parent.width
                            spacing: view.px(8)
                            QueueButton {
                                objectName: "queueStackHeldReady:" + draftRow.modelData.id
                                qv: view
                                maxWidth: parent.width
                                pending: view.readyBusy({ id: draftRow.modelData.id, stack: card.n.id, state: "draft" })
                                reserveText: qsTr("Mark ready")
                                text: pending ? qsTr("Marking\u2026") : reserveText; primary: true; size: 32
                                onClicked: view.markReady(draftRow.modelData.id)
                            }
                            QueueButton {
                                objectName: "queueStackHeldDrop:" + draftRow.modelData.id
                                qv: view
                                maxWidth: parent.width
                                readonly property bool confirming: heldCol.confirmDrop === draftRow.modelData.id
                                text: confirming ? qsTr("Click again to drop") : qsTr("Drop")
                                primary: confirming; fill: view.cDanger; size: 32
                                onClicked: {
                                    if (!confirming) {
                                        heldCol.confirmDrop = draftRow.modelData.id
                                        heldDropLapse.restart()
                                        return
                                    }
                                    heldCol.confirmDrop = ""
                                    view.act("queue_drop", draftRow.modelData.id)
                                }
                            }
                        }
                    }
                }
            }
            Flow {
                width: parent.width
                spacing: view.px(8)
                topPadding: 2
                QueueButton {
                    objectName: "queueStackCopy:" + card.n.id
                    qv: view
                    maxWidth: parent.width
                    visible: card.n.role === "stack_ready"
                    text: qsTr("Copy branch"); size: 32
                    onClicked: view.copyBranch(card.n.ready.branch)
                }
                QueueButton {
                    objectName: "queueStackDiff:" + card.n.id
                    qv: view
                    visible: card.n.role === "stack_ready"
                    text: qsTr("Open diff"); size: 32
                    onClicked: view.openStackDiff(card.n.id)
                }
                QueueButton {
                    objectName: "queueStackPr:" + card.n.id
                    qv: view
                    maxWidth: parent.width
                    // Pushes the branch, creates its PR (or finds the
                    // open one), and opens it.
                    // Once it has, View PR just opens it; after a
                    // fix moved the branch, Push to PR updates it.
                    // Not while its base waits for a PR of its own.
                    // With the integration view (card.n.next), its one
                    // next step instead: Open PR, Push to PR, Preview
                    // update, Refresh or View PR; none where nothing
                    // should be pushed (wait, resolve, a merged PR).
                    readonly property var nx: card.n.next || null
                    visible: card.n.role === "stack_ready" &&
                             (nx ? !!nx.label && !(view.confirmPush && view.confirmPush.stack === card.n.id)
                                 : (opened || (!!view.status.gh && !r.pr_waits)))
                    readonly property var r: card.n.ready || ({})
                    readonly property bool opened: nx ? view.prOpen(nx) : (!!r.pr_url && !!r.pr_current)
                    readonly property bool unsure: view.prPhase(card.n.id) === "unsure"
                    enabled: !view.prBusy(card.n.id) && (unsure || !nx || !!nx.enabled)
                    text: view.prLabel(card.n.id, nx ? nx.label
                          : opened ? qsTr("View PR")
                          : r.pr_url ? qsTr("Update PR") : qsTr("Open PR"), nx ? nx.action : "")
                    primary: !card.agentAtWork; size: 32
                    onClicked: nx || unsure ? view.runNext(card.n.id, nx)
                                  : opened ? Qt.openUrlExternally(r.pr_url) : view.openStackPr(card.n.id, {}, !!r.pr_url)
                }
                // Beside Fix with an agent, for a check that failed.
                QueueButton {
                    objectName: "queueStackAlso:" + card.n.id
                    qv: view
                    maxWidth: parent.width
                    readonly property var also: (card.n.next || {}).also || null
                    visible: card.n.role === "stack_ready" && !!also
                    enabled: !view.prBusy(card.n.id) && !!also && !!also.enabled
                    text: !also ? "" : view.prPhase(card.n.id) === "rerunning"
                          ? view.prLabel(card.n.id, also.label, also.action) : also.label
                    size: 32
                    onClicked: view.runNext(card.n.id, also)
                }
                // Whatever comes first, for a PR behind its base.
                QueueButton {
                    objectName: "queueStackUpdate:" + card.n.id
                    qv: view
                    maxWidth: parent.width
                    readonly property var update: (card.n.next || {}).update || null
                    visible: card.n.role === "stack_ready" && !!update
                    enabled: !view.prBusy(card.n.id) && !!update && !!update.enabled
                    text: !update ? "" : view.prPhase(card.n.id) === "branching"
                          ? view.prLabel(card.n.id, update.label, update.action) : update.label
                    size: 32
                    onClicked: view.runNext(card.n.id, update)
                }
                // After a preview: what's on origin, and the push
                // that goes only if it's still there.
                QueueButton {
                    objectName: "queueStackPushAnyway:" + card.n.id
                    qv: view
                    visible: card.n.role === "stack_ready" && !!view.confirmPush && view.confirmPush.stack === card.n.id
                    enabled: !view.prBusy(card.n.id)
                    text: view.prLabel(card.n.id, qsTr("Update PR")); primary: true; size: 32
                    onClicked: view.openStackPr(card.n.id, view.confirmPush.expect, true)
                }
                QueueButton {
                    objectName: "queueStackPushCancel:" + card.n.id
                    qv: view
                    visible: card.n.role === "stack_ready" && !!view.confirmPush && view.confirmPush.stack === card.n.id
                    enabled: !view.prBusy(card.n.id)
                    text: qsTr("Cancel"); size: 32
                    onClicked: view.confirmPush = null
                }
                QueueButton {
                    objectName: "queueStackDismiss:" + card.n.id
                    qv: view
                    visible: card.n.role === "stack_ready"
                    // With its PR open the card stays until that's merged,
                    // unless you close it.
                    readonly property bool opened: card.n.next ? view.prOpen(card.n.next)
                        : !!(card.n.ready || {}).pr_url && !!(card.n.ready || {}).pr_current
                    text: opened ? qsTr("Close") : qsTr("Dismiss"); size: 32
                    onClicked: view.dismissStack(card.n.id)
                    ToolTip.visible: hovered && opened
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Hide this card and stop following its PR. Once the PR is merged the card goes by itself.")
                }
                // Its worker was stopped at its time limit: carrying on
                // comes first, then Accept.
                QueueButton {
                    qv: view
                    visible: card.timedOut
                    objectName: "queueNeedsResume:" + card.n.id
                    text: qsTr("Resume"); primary: true; size: 32
                    onClicked: view.resume(card.n.id)
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: view.resumeTip(card.n)
                }
                RecheckButton {
                    item: card.n
                    visible: card.recheckable && !card.timedOut
                    objectName: "queueNeedsRecheck:" + card.n.id
                    primary: true
                }
                QueueButton {
                    qv: view
                    visible: card.n.role === "review" && !card.unsent
                    objectName: "queueNeedsAccept:" + card.n.id
                    // Filled unless the reviewer said otherwise, or the work isn't checked.
                    readonly property string v: card.n.verdict || ""
                    text: qsTr("Accept"); size: 32
                    primary: !card.timedOut && v !== "send_back" && v !== "needs_you" && !view.uncheckedWork(card.n); fill: v ? view.cDone : view.cNeeds
                    onClicked: view.accept(card.n.id)
                }
                RecheckButton {  // after Resume and Accept
                    item: card.n
                    visible: card.recheckable && card.timedOut
                    objectName: "queueNeedsRecheckAfter:" + card.n.id
                }
                QueueButton {
                    qv: view
                    visible: card.n.role === "review" && !card.unsent
                    objectName: "queueNeedsSendBack:" + card.n.id
                    text: qsTr("Send back"); size: 32
                    primary: !card.timedOut && card.n.verdict === "send_back" && !view.needsRecheck(card.n); fill: view.cDanger
                    onClicked: view.openReview(card.n.id, true)
                }
                QueueButton {
                    qv: view
                    visible: card.n.role === "review" && !card.unsent && !!card.n.worktree
                    objectName: "queueNeedsDiff:" + card.n.id
                    text: qsTr("Diff"); size: 32
                    onClicked: view.openItemDiff(card.n)
                }
                QueueButton {
                    qv: view
                    visible: card.n.role === "blocked" && !card.unsent
                    objectName: "queueNeedsAnswer:" + card.n.id
                    maxWidth: parent.width
                    text: card.leadReply ? qsTr("Review the lead's answer…") : qsTr("Answer…")
                    primary: true; fill: view.cBlocked; size: 32
                    onClicked: view.answerCard(card.n.id, card.draft, card.leadReply)
                }
                QueueButton {
                    qv: view
                    visible: card.n.role === "blocked" && !card.unsent && view.hasWorkers(card.n)
                    objectName: "queueNeedsOpen:" + card.n.id
                    text: qsTr("Open"); size: 32
                    onClicked: view.openItem(card.n.id)
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: view.openTip
                }
                QueueButton {
                    qv: view
                    visible: card.n.role === "stale" && !card.unsent
                    objectName: "queueNeedsRetry:" + card.n.id
                    text: qsTr("Retry"); primary: true; fill: view.cBlocked; size: 32
                    onClicked: view.act("queue_retry", card.n.id)
                }
            }
            // Why its PR button did nothing, or isn't there.
            Text {
                objectName: "queueStackPrProblem:" + card.n.id
                readonly property var r: card.n.ready || ({})
                readonly property bool noGh: !card.n.next && view.status.gh === false && !r.pr_waits
                                             && !(r.pr_url && r.pr_current)
                width: parent.width
                visible: card.n.role === "stack_ready" && text.length > 0
                text: view.prProblem(card.n.id, card.n.next)
                      || (noGh ? qsTr("Open PR needs the GitHub CLI (gh) on cortlandd's PATH") : "")
                color: noGh && !view.prProblem(card.n.id, null) ? view.cBlocked : view.cDanger
                wrapMode: Text.WordWrap
                font.pixelSize: view.px(12)
            }
        }
    }

    // --- a folded repository's rows ----------------------------------------------------------------
    readonly property var stepNames: [qsTr("Work"), qsTr("Checks"), qsTr("Review"), qsTr("Accept"), qsTr("PR")]
    // The steps' columns: at the same place in every section, as each is as
    // wide as the page. Beside the title, or under it where they don't fit.
    readonly property real rowIndent: px(20)
    readonly property bool stepsBeside: mainCol.width - 5 * px(76) - px(24) >= px(240)
    readonly property real stepWidth: stepsBeside ? px(76) : Math.min(px(76), (mainCol.width - rowIndent) / 5)
    readonly property real stepsX: stepsBeside ? Math.min(px(480), mainCol.width - 5 * stepWidth) : rowIndent
    component StepNames: Row {
        objectName: "queueStepNames"
        x: view.stepsX
        Repeater {
            model: view.stepNames
            Text {
                required property string modelData
                width: view.stepWidth
                horizontalAlignment: Text.AlignHCenter
                elide: Text.ElideRight
                text: modelData
                color: view.cSub
                font.pixelSize: view.px(11)
            }
        }
    }
    // The five steps: those done, the one it's at (-1: none yet) with the
    // item's own dot, and the rest hollow.
    component Steps: Item {
        id: steps
        property int step: -1
        property string role: "waiting"
        property string kind: "ring"
        width: 5 * view.stepWidth
        height: 22
        Repeater {
            model: 5
            delegate: Item {
                id: stepCol
                required property int index
                x: index * view.stepWidth
                width: view.stepWidth
                height: steps.height
                Rectangle {
                    visible: stepCol.index < 4
                    x: (parent.width + stepDot.width) / 2
                    y: parent.height / 2 - 1
                    width: parent.width - stepDot.width; height: 2
                    color: stepCol.index < steps.step ? view.cDone : view.cEdge
                }
                Dot {
                    id: stepDot
                    objectName: "queueStepDot"
                    anchors.centerIn: parent
                    role: stepCol.index < steps.step ? "done" : stepCol.index === steps.step ? steps.role : "waiting"
                    kind: stepCol.index < steps.step ? "filled" : stepCol.index === steps.step ? steps.kind : "ring"
                    scaleBy: 0.7
                }
            }
        }
    }
    // One of queue::foldedRows' rows. A click opens the drawer.
    component FoldedRow: Item {
        id: fr
        property var r: ({})
        readonly property var item: r.item || null
        readonly property int step: r.step === undefined ? -1 : r.step
        readonly property string title: r.stack || !item ? r.title || "" : view.titleOf(item)
        readonly property string place: r.phase ? qsTr("%1 of %2").arg(r.phase).arg(r.total) : ""
        readonly property real textWidth: Math.max(0, (view.stepsBeside ? view.stepsX - view.px(16) : width) - view.rowIndent)
        objectName: "queueRow:" + (r.id || "")
        width: parent ? parent.width : 0
        height: (rowFixes.visible ? rowFixes.y + rowFixes.height : rowFixes.y) + view.px(4)
        function open() {
            if (r.accepted) view.openFor(r.id)
            else view.rowTapped(item)
        }
        Accessible.role: Accessible.Button
        Accessible.name: [title, place, r.status || "",
                          step < 0 ? qsTr("not started") : qsTr("step: %1").arg(view.stepNames[step])].filter(x => x).join(", ")
        Accessible.onPressAction: open()
        Rectangle {
            anchors.fill: parent
            visible: rowHover.hovered || (!!fr.item && view.selected === fr.item.id)
            color: Qt.rgba(1, 1, 1, 0.04)
        }
        Text {
            id: rowTitle
            objectName: "queueRowTitle:" + (fr.r.id || "")
            x: view.rowIndent
            y: view.px(4)
            width: Math.min(implicitWidth, Math.max(0, fr.textWidth - (rowPlace.visible ? rowPlace.implicitWidth + view.px(10) : 0)))
            text: fr.title
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: view.cText
            font.pixelSize: view.px(13)
            font.weight: Font.Medium
            Accessible.ignored: true  // the row says it
            HoverHandler { id: rowTitleHover }
            ToolTip.visible: rowTitleHover.hovered && (truncated || !!fr.r.phase)
            ToolTip.delay: 600
            ToolTip.text: text + (fr.r.phase ? "\n" + (fr.item.label || fr.item.title || "") : "")
        }
        Text {
            id: rowPlace
            objectName: "queueRowPhase:" + (fr.r.id || "")
            visible: text.length > 0
            x: rowTitle.x + rowTitle.width + view.px(10)
            anchors.baseline: rowTitle.baseline
            text: fr.place
            color: view.cSub
            font.pixelSize: view.px(12)
            Accessible.ignored: true
        }
        Text {
            id: rowStatus
            objectName: "queueRowStatus:" + (fr.r.id || "")
            x: view.rowIndent
            y: rowTitle.y + rowTitle.height + view.px(2)
            width: Math.min(implicitWidth, fr.textWidth)
            text: fr.r.status || ""
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: view.tone(fr.r.role)
            font.pixelSize: view.px(12)
            Accessible.ignored: true
            HoverHandler { id: rowStatusHover }
            ToolTip.visible: rowStatusHover.hovered && truncated
            ToolTip.delay: 600
            ToolTip.text: text
        }
        Steps {
            id: rowSteps
            objectName: "queueRowSteps:" + (fr.r.id || "")
            x: view.stepsX
            y: view.stepsBeside ? rowTitle.y + (rowTitle.height - height) / 2 : rowStatus.y + rowStatus.height + view.px(4)
            step: fr.step
            role: fr.r.role || "waiting"
            kind: fr.r.dot || "ring"
        }
        HoverHandler { id: rowHover; cursorShape: Qt.PointingHandCursor }
        Tap { onTapped: fr.open() }
        FixBadge {
            id: rowFixes
            objectName: "queueRowFixes:" + (fr.r.id || "")
            readonly property var station: view.stationOfFix(fr.r, sum.first)
            x: view.rowIndent
            y: (view.stepsBeside ? rowStatus : rowSteps).y + (view.stepsBeside ? rowStatus : rowSteps).height
            maxWidth: fr.textWidth
            fixes: view.trackFixes(fr.r)
            opens: station ? station.id : ""
        }
    }

    // What the tracks' marks mean.
    component Legend: Flow {
        width: parent ? parent.width : 0
        topPadding: view.px(12)
        spacing: view.px(22)
        Repeater {
            model: [
                { label: qsTr("done"), role: "done", kind: "filled" },
                { label: qsTr("review"), role: "review", kind: "ring", strong: true },
                { label: qsTr("blocked"), role: "blocked", kind: "ring", strong: true },
                { label: qsTr("running"), role: "running", kind: "filled" },
                { label: qsTr("ready / waiting"), role: "waiting", kind: "ring" },
                { label: qsTr("draft"), role: "draft", kind: "dashed" }
            ]
            delegate: Row {
                required property var modelData
                spacing: view.px(6)
                Item {
                    anchors.verticalCenter: parent.verticalCenter
                    width: view.px(12); height: width
                    Rectangle {
                        visible: modelData.kind !== "dashed"
                        anchors.centerIn: parent
                        width: view.px(modelData.kind === "filled" ? 10 : 12); height: width; radius: width / 2
                        color: modelData.kind === "filled" ? view.tone(modelData.role) : "transparent"
                        border.width: modelData.kind === "ring" ? 2 : 0
                        border.color: modelData.strong ? view.tone(modelData.role) : view.cMuted
                    }
                    Dot {
                        visible: modelData.kind === "dashed"
                        anchors.centerIn: parent
                        role: "draft"; kind: "dashed"; scaleBy: 12 / 14
                    }
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: modelData.label
                    color: view.cSub
                    font.pixelSize: view.px(12)
                }
            }
        }
        Row {
            spacing: view.px(6)
            Spur { anchors.verticalCenter: parent.verticalCenter }
            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("fix"); color: view.cSub; font.pixelSize: view.px(12) }
        }
    }

    // --- the pieces the page shows among other repositories' ------------------------------------------
    // Made with createObject by QueuePage, each of them this queue's: what's
    // pressed on it acts here.
    readonly property Component cardPiece: Component { NeedsCard {} }
    readonly property Component proposalPiece: Component { QueueProposal { qv: view; diagram: proposalDiagram } }
    readonly property Component pastPiece: Component { PastRun {} }
    readonly property Component legendPiece: Component { Legend {} }

    // --- layout --------------------------------------------------------------------------------------
    readonly property real drawerWidth: narrow ? frame.width : Math.min(440, Math.max(380, frame.width * 0.3))

    Flickable {
        id: mainFlick
        interactive: !view.part
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        width: view.part || view.narrow || !view.drawerOpen ? view.width : view.width - view.drawerWidth
        contentWidth: width
        contentHeight: mainCol.implicitHeight + mainCol.y * 2
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        Column {
            id: mainCol
            x: view.part ? view.panelPad : view.narrow ? view.px(12) : view.px(40)
            y: view.part ? view.panelPad : view.narrow ? view.px(12) : view.px(32)
            width: mainFlick.width - 2 * x
            spacing: view.part ? view.px(14) : view.narrow ? view.px(20) : view.px(36)

            // Header. Wide: the repository on the left; the runner, how many
            // run and + Add on the right (those only once there are items).
            // Narrow (the sidebar's title bar names the repository): one row,
            // the runner on the left and + Add on the right, once there are items.
            // A section of the page has them whenever there's a queue, so there's
            // always a + Add, and narrow, its name over them.
            Item {
                id: header
                visible: view.part || !view.narrow || (view.hasRoot && view.hasItems)
                width: parent.width
                // Folded, its runner and + Add are away with its tracks.
                readonly property bool acts: view.hasRoot && !view.folded && (view.hasItems || (view.part && !emptyState.visible))
                // The steps' names over the rows: on this line where nothing
                // comes between, else right above them.
                readonly property bool namesSteps: view.foldedRows.length > 0 && view.stepsBeside && !notesCol.visible
                readonly property real besideRunner: width - headRight.width - view.px(16)
                // On a panel a long name gives way to the runner and + Add beside
                // it, unless that leaves it next to nothing.
                readonly property real nameRoom: (namesSteps ? view.stepsX
                                                  : view.panel && headRight.visible && besideRunner >= view.px(160) ? besideRunner : width)
                                                 - (foldedCount.visible ? foldedCount.implicitWidth + headLeft.spacing : 0)
                readonly property bool stacked: !view.narrow && headRight.visible
                                                && headLeft.width + headRight.width + view.px(16) > width
                height: view.narrow ? (view.part ? headLeft.height : 0)
                                      + (narrowHead.visible ? narrowHead.y - (view.part ? headLeft.height : 0) + narrowHead.height : 0)
                        : stacked ? headLeft.height + view.px(10) + headRight.height
                        : Math.max(headLeft.height, headRight.visible ? headRight.height : 0)
                Row {
                    id: headLeft
                    visible: view.part || !view.narrow
                    y: header.stacked || view.narrow ? 0 : (header.height - height) / 2
                    spacing: view.px(14)
                    Text {
                        id: headTitle
                        // The chevron's, and on a panel the folder's.
                        leftPadding: view.part ? view.rowIndent + (view.panel ? view.px(27) : 0) : 0
                        objectName: view.part ? "queueSectionName" : ""
                        text: view.part ? view.repoLabel : qsTr("Queue")
                        textFormat: Text.PlainText
                        width: view.part ? Math.min(implicitWidth, Math.max(view.px(80), header.nameRoom)) : implicitWidth
                        elide: Text.ElideMiddle
                        color: view.cText
                        // The fold area is over it, and takes the hover.
                        ToolTip.visible: foldHover.hovered
                        ToolTip.delay: 600
                        ToolTip.text: (qm.root || view.directory) + (qm.defaultBranch ? " · " + qm.defaultBranch : "")
                        font.pixelSize: view.px(view.panel ? 20 : view.part ? 16 : 22)
                        font.weight: view.panel ? Font.Bold : Font.DemiBold
                        font.letterSpacing: -0.2
                    }
                    // Folded, what runs there; open, that's by its runner.
                    Text {
                        id: foldedCount
                        objectName: "queueFoldedCount"
                        visible: view.folded && text.length > 0
                        anchors.baseline: headTitle.baseline
                        text: view.runningText(false)
                        color: view.cSub
                        font.pixelSize: view.px(12)
                    }
                    Text {
                        objectName: "queueRepoName"
                        visible: !view.part && qm.repoName.length > 0
                        anchors.baseline: headTitle.baseline
                        text: qm.repoName + (qm.defaultBranch ? " · " + qm.defaultBranch : "")
                        color: view.cSub
                        font.family: view.mono
                        font.pixelSize: view.px(13)
                    }
                }
                // Its name and chevron: a click folds it, or opens it.
                Item {
                    id: foldHit
                    objectName: "queueFold"
                    visible: view.part
                    y: headLeft.y
                    width: headTitle.width
                    height: headLeft.height
                    Accessible.role: Accessible.Button
                    Accessible.name: (view.folded ? qsTr("Open %1") : qsTr("Fold %1")).arg(view.repoLabel)
                    Accessible.onPressAction: view.foldToggled()
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        width: view.px(14)
                        horizontalAlignment: Text.AlignHCenter
                        text: "›"
                        rotation: view.folded ? 0 : 90
                        Behavior on rotation { NumberAnimation { duration: 150; easing.type: Easing.OutQuad } }
                        color: foldHover.hovered ? view.cText : view.cSub
                        font.pixelSize: view.px(17)
                        font.weight: Font.DemiBold
                        Accessible.ignored: true
                    }
                    VectorIcon {
                        objectName: "queueSectionFolder"
                        visible: view.panel
                        x: view.rowIndent
                        anchors.verticalCenter: parent.verticalCenter
                        width: view.px(19); height: width
                        svg: '<path d="M3 7a2 2 0 0 1 2-2h4l2 2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z"/>'
                        color: view.cSub
                    }
                    HoverHandler { id: foldHover; cursorShape: Qt.PointingHandCursor }
                    Tap { onTapped: view.foldToggled() }
                }
                StepNames {
                    visible: header.namesSteps
                    y: headLeft.y + headTitle.baselineOffset - baselineOffsetOfNames
                    readonly property real baselineOffsetOfNames: children.length > 0 ? children[0].baselineOffset || 0 : 0
                }
                Row {
                    id: headRight
                    visible: !view.narrow && header.acts
                    x: header.width - width
                    y: header.stacked ? headLeft.height + view.px(10) : (header.height - height) / 2
                    spacing: view.px(10)
                    RunnerPill {}
                    RunningCount {}
                    QueueButton {
                        objectName: "queueAdd"
                        qv: view
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("+ Add")
                        primary: true
                        onClicked: view.addItem()
                    }
                }
                Item {
                    id: narrowHead
                    visible: view.narrow && header.acts
                    y: view.part ? headLeft.height + view.px(8) : 0
                    width: parent.width
                    height: stacked ? narrowAdd.y + narrowAdd.height : narrowRunner.height
                    // The runner's label is the long one where it fits beside
                    // + Add, else "Pause" (the glyph and tooltip say the
                    // rest). Where not even that fits, + Add goes below, and
                    // the runner has the row.
                    readonly property string longLabel: view.runnerOn ? qsTr("Pause runner") : qsTr("Start runner")
                    readonly property string shortLabel: view.runnerOn ? qsTr("Pause") : qsTr("Start")
                    readonly property real longWidth: narrowRunner.chrome + Math.ceil(longMetrics.advanceWidth)
                    readonly property real shortWidth: narrowRunner.chrome + Math.ceil(shortMetrics.advanceWidth)
                    readonly property real besideAdd: width - narrowAdd.width - view.px(6)
                    readonly property bool stacked: shortWidth > besideAdd
                    TextMetrics { id: longMetrics; font: narrowRunner.labelFont; text: narrowHead.longLabel }
                    TextMetrics { id: shortMetrics; font: narrowRunner.labelFont; text: narrowHead.shortLabel }
                    RunnerPill {
                        id: narrowRunner
                        objectName: "queueNarrowRunner"
                        anchors.verticalCenter: undefined
                        maxWidth: narrowHead.width
                        text: narrowHead.longWidth <= (narrowHead.stacked ? narrowHead.width : narrowHead.besideAdd)
                              ? narrowHead.longLabel : narrowHead.shortLabel
                    }
                    QueueButton {
                        id: narrowAdd
                        objectName: "queueNarrowAdd"
                        qv: view
                        line: view.cRule; edge: view.cEdge
                        size: 34
                        maxWidth: narrowHead.width
                        x: narrowHead.stacked ? 0 : narrowHead.width - width
                        y: narrowHead.stacked ? narrowRunner.height + view.px(8) : 0
                        text: qsTr("+ Add")
                        onClicked: view.addItem()
                    }
                }
            }

            // What stops things: the runner paused with work it would start,
            // why nothing starts, no checks (here once there are items; on an
            // empty queue it sits under the empty message), files that couldn't be read
            // or adopted, or why there's nothing to show at all.
            Column {
                id: notesCol
                width: parent.width
                spacing: view.px(8)
                readonly property bool showPaused: view.hasItems && !view.runnerOn
                    && ((view.counts.startable || 0) > 0 || (view.status.paused_why || "").length > 0)
                readonly property bool showMoving: !view.folded && view.narrow && view.hasItems && view.runnerOn
                    && (view.counts.running || 0) > 0
                // Items waiting their turn say so on their stations, and with
                // every worker busy the running count and its max say it.
                readonly property bool showWhy: view.hasItems && view.runnerOn && (view.status.why || "").length > 0
                    && !view.status.why.startsWith("Max workers reached")
                    && !/^q[a-z0-9]{4} waits for [^;]*(; q[a-z0-9]{4} waits for [^;]*)*$/.test(view.status.why)
                readonly property bool showChecks: !view.folded && view.noChecks && view.hasItems
                readonly property bool showNotice: !view.part && view.notice.length > 0 && !view.drawerOpen && !view.reviewOpen && !view.empty
                // Its first answer takes long: said, while the others show.
                readonly property bool showReading: view.part && !qm.loaded && slowTimer.late
                Timer {
                    id: slowTimer
                    property bool late: false
                    interval: 1000
                    running: view.part && qm.active && !qm.loaded
                    onTriggered: late = true
                }
                visible: showReading || qm.error.length > 0 || showPaused || showMoving || showWhy || showChecks
                         || qm.errors.length > 0 || showNotice
                Text {
                    objectName: "queueReading"
                    width: parent.width
                    visible: parent.showReading
                    text: qsTr("Still reading this queue\u2026")
                    color: view.cSub
                    wrapMode: Text.WordWrap
                    font.pixelSize: view.px(13)
                }
                Text {
                    objectName: "queueError"
                    width: parent.width
                    visible: qm.error.length > 0
                    text: qm.error
                    color: view.cSub
                    wrapMode: Text.WordWrap
                    font.pixelSize: view.px(13)
                }
                // The runner is off with work it would start.
                Note {
                    objectName: "queuePausedLine"
                    visible: parent.showPaused
                    dot: view.status.paused_why ? view.cBlocked : view.cMuted
                    text: {
                        const n = view.counts.startable || 0
                        let t = "<font color='" + view.cText + "'>"
                        t += view.status.paused_why ? qsTr("Runner paused:") + "</font> " + view.esc(view.status.paused_why)
                                                    : qsTr("Runner paused") + "</font>"
                        if (n > 0) t += " · " + (n === 1 ? qsTr("1 ready item waits") : qsTr("%1 ready items wait").arg(n))
                        return t
                    }
                    tip: qsTr("Ready items won't start until you start the runner.")
                }
                // Running (the sidebar, whose header has no count): what runs.
                Note {
                    objectName: "queueMovingLine"
                    visible: parent.showMoving
                    dot: view.cRunning
                    text: "<font color='" + view.cText + "'>" + qsTr("%1 running").arg(view.counts.running || 0) + "</font> · "
                          + qsTr("up to %1 at once").arg(view.status.max_running || config.queueMaxRunning)
                }
                Note {
                    objectName: "queueWhyLine"
                    visible: parent.showWhy
                    dot: view.cMuted
                    text: "<font color='" + view.cText + "'>" + qsTr("Nothing starts:") + "</font> " + view.esc(view.status.why || "")
                }
                ChecksNote { visible: parent.showChecks }
                Repeater {
                    model: qm.errors
                    Text {
                        required property string modelData
                        width: parent.width
                        text: modelData
                        color: view.cDanger
                        wrapMode: Text.WordWrap
                        font.pixelSize: view.px(12)
                    }
                }
                Text {
                    id: noticeLine
                    width: parent.width
                    visible: parent.showNotice
                    text: view.notice
                    color: view.noticeIsError ? view.cDanger : view.cSub
                    wrapMode: Text.WordWrap
                    font.pixelSize: view.px(12)
                }
            }

            // --- Proposed plans -------------------------------------------------------------------------
            // An agent's plan, before anything is added: you choose the
            // workers, reviewers and how hands-off, then Add (QueueProposal).
            Column {
                objectName: "queueProposalsSection"
                visible: !view.part && view.hasRoot && view.proposals.length > 0
                width: parent.width
                spacing: view.px(14)
                SectionTitle { text: view.proposals.length === 1 ? qsTr("Proposed plan") : qsTr("Proposed plans") }
                // By count, not the list: each refresh brings a new list, and
                // a new delegate would lose the choices made in the preview.
                Repeater {
                    model: view.part ? 0 : view.proposals.length
                    delegate: QueueProposal {
                        required property int index
                        qv: view
                        width: parent.width
                        proposal: view.proposals[index] || ({})
                        diagram: proposalDiagram
                    }
                }
            }
            // The proposal's phases on a track: the tracks' own stations.
            Component {
                id: proposalDiagram
                Row {
                    readonly property var stations: parent ? parent.stations || [] : []
                    Repeater {
                        model: parent.stations
                        delegate: StationColumn {
                            required property var modelData
                            required property int index
                            item: modelData
                            last: index === parent.stations.length - 1
                            colWidth: view.px(view.narrow ? 170 : 230)
                            edge: view.cBorder  // on the plan's card, not the panel
                        }
                    }
                }
            }

            // --- Needs you ---------------------------------------------------------------------------
            // Hidden while nothing needs you. Its counts sit after the title
            // on the same line, held clear of it (and elided) in the sidebar.
            Column {
                objectName: "queueNeedsSection"
                visible: !view.part && view.hasRoot && view.needs.length > 0
                width: parent.width
                spacing: view.px(14)
                Item {
                    width: parent.width
                    height: Math.max(needsTitle.implicitHeight, needsCount.implicitHeight)
                    SectionTitle {
                        id: needsTitle
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Needs you")
                    }
                    Text {
                        id: needsCount
                        objectName: "queueNeedsCount"
                        // Letter spacing isn't in a Text's width: measure the title's ink.
                        x: needsTitleMetrics.advanceWidth + view.px(12)
                        width: Math.max(0, parent.width - x)
                        visible: width > view.px(16)  // none left beside the title
                        anchors.verticalCenter: parent.verticalCenter
                        horizontalAlignment: Text.AlignRight
                        elide: Text.ElideRight
                        text: view.needsCountText(view.counts)
                        color: view.cSub
                        font.pixelSize: view.px(12)
                    }
                    TextMetrics {
                        id: needsTitleMetrics
                        font: needsTitle.font
                        text: needsTitle.text.toLocaleUpperCase(Qt.locale())
                    }
                }
                Grid {
                    id: needsGrid
                    visible: view.needs.length > 0
                    width: parent.width
                    readonly property real gap: view.px(12)
                    columns: Math.max(1, Math.floor((width + gap) / (view.px(280) + gap)))
                    columnSpacing: gap
                    rowSpacing: gap
                    readonly property real cardWidth: (width - (columns - 1) * gap) / columns
                    Repeater {
                        model: view.part ? [] : view.needs
                        delegate: NeedsCard {
                            required property var modelData
                            n: modelData
                            width: needsGrid.cardWidth
                        }
                    }
                }
            }

            // --- Folded: a row for each piece of work ------------------------------------------------------
            Column {
                objectName: "queueFoldedRows"
                visible: view.hasRoot && (view.foldedRows.length > 0 || view.foldedDrafts > 0)
                width: parent.width
                spacing: view.px(2)
                StepNames { visible: view.foldedRows.length > 0 && !header.namesSteps }
                // By count, not the list: a refresh keeps each row, so what
                // pulses goes on pulsing.
                Repeater {
                    model: view.foldedRows.length
                    delegate: FoldedRow {
                        required property int index
                        r: view.foldedRows[index] || ({})
                    }
                }
                Text {
                    objectName: "queueFoldedDrafts"
                    visible: view.foldedDrafts > 0
                    x: view.rowIndent
                    topPadding: view.px(4)
                    text: view.foldedDrafts === 1 ? qsTr("1 draft") : qsTr("%1 drafts").arg(view.foldedDrafts)
                    color: view.cSub
                    font.pixelSize: view.px(12)
                }
            }

            // --- Tracks ----------------------------------------------------------------------------------
            Column {
                id: tracksSection
                objectName: "queueTracksSection"
                visible: view.hasRoot && !view.folded && (view.tracks.length > 0 || view.loose.length > 0)
                width: parent.width
                spacing: view.px(6)
                SectionTitle {
                    visible: !view.part
                    text: qsTr("Tracks")
                    tip: view.termTip("track") + "\n" + view.termTip("stack")
                    bottomPadding: view.px(view.narrow ? 4 : 10)
                }

                // Wide: a track per stack, then the loose items' row.
                Column {
                    id: wideTracks
                    visible: !view.narrow
                    width: parent.width
                    property int dragIndex: -1
                    property int dropIndex: -1
                    Repeater {
                        id: trackRepeater
                        model: view.narrow || view.folded ? [] : view.tracks
                        delegate: Item {
                            id: track
                            required property var modelData
                            required property int index
                            readonly property var t: modelData
                            width: wideTracks.width
                            height: trackFlow.implicitHeight + view.px(36)
                            z: trackDrag.active ? 10 : 0
                            transform: Translate { y: trackDrag.active ? trackDrag.translation.y : 0 }
                            Rectangle { width: parent.width; height: 1; color: view.cRule }
                            Rectangle {  // where a dragged track lands
                                visible: wideTracks.dropIndex === track.index && wideTracks.dragIndex !== track.index
                                width: parent.width; height: 2; color: view.cNeeds
                            }
                            Flow {
                                id: trackFlow
                                y: view.px(18)
                                width: parent.width
                                spacing: view.px(24)
                                Column {
                                    id: trackHead
                                    width: view.px(190)
                                    spacing: view.px(6)
                                    Text {
                                        width: parent.width
                                        text: track.t.title
                                        color: view.cText
                                        elide: Text.ElideRight
                                        font.pixelSize: view.px(15)
                                        font.weight: Font.DemiBold
                                    }
                                    Text {
                                        objectName: "queueTrackCount:" + track.t.stack
                                        width: parent.width
                                        wrapMode: Text.WordWrap
                                        text: track.t.stack + " · " + view.trackCountTip(track.t)
                                              + (track.t.worker ? " · " + track.t.worker : "")
                                        color: view.cSub
                                        font.pixelSize: view.px(12)
                                        HoverHandler { id: trackCountHover }
                                        ToolTip.visible: trackCountHover.hovered
                                        ToolTip.delay: 600
                                        ToolTip.text: view.termTip("phase")
                                    }
                                    TrackLead { of: track.t; width: parent.width }
                                    Rectangle {
                                        width: view.px(120); height: 3; radius: 2
                                        color: view.cRule
                                        clip: true
                                        Rectangle {
                                            height: 3; radius: 2
                                            width: parent.width * track.t.progress
                                            color: view.cDone
                                            Behavior on width { NumberAnimation { duration: 300; easing.type: Easing.OutCubic } }
                                        }
                                    }
                                    // Its drafts, phases and fixes, all at once.
                                    QueueButton {
                                        objectName: "queueTrackReady:" + track.t.stack
                                        qv: view
                                        line: view.cRule; edge: view.cEdge
                                        shown: view.trackHasDrafts(track.t)
                                        size: 26
                                        pending: !!view.readying[track.t.stack]
                                        reserveText: qsTr("Mark track ready")
                                        text: pending ? qsTr("Marking\u2026") : reserveText
                                        onClicked: view.markReady(track.t.stack)
                                        ToolTip.visible: hovered
                                        ToolTip.delay: 600
                                        ToolTip.text: qsTr("Mark every draft on this track ready (Start runner starts them)")
                                    }
                                    HoverHandler { cursorShape: trackDrag.active ? Qt.ClosedHandCursor : Qt.OpenHandCursor }
                                    DragHandler {
                                        id: trackDrag
                                        target: null
                                        xAxis.enabled: false
                                        onActiveChanged: {
                                            if (active) { wideTracks.dragIndex = track.index; return }
                                            const before = wideTracks.dropIndex
                                            wideTracks.dragIndex = -1
                                            wideTracks.dropIndex = -1
                                            if (before === track.index || before === track.index + 1) return
                                            const target = before >= 0 && before < view.tracks.length ? "s:" + view.tracks[before].stack : ""
                                            view.moveUnit("s:" + track.t.stack, target)
                                        }
                                        onTranslationChanged: if (active) {
                                            const yMid = track.y + track.height / 2 + translation.y
                                            let to = trackRepeater.count
                                            for (let i = 0; i < trackRepeater.count; ++i) {
                                                const it = trackRepeater.itemAt(i)
                                                if (it && yMid < it.y + it.height / 2) { to = i; break }
                                            }
                                            wideTracks.dropIndex = to
                                        }
                                    }
                                }
                                // Phases wrap onto more rows rather than run off the edge.
                                Flow {
                                    id: stationRow
                                    width: Math.max(view.px(400), trackFlow.width - trackHead.width - trackFlow.spacing)
                                    topPadding: 2
                                    bottomPadding: 6
                                    spacing: view.px(14)
                                    Repeater {
                                        model: track.t.stations
                                        delegate: StationColumn {
                                            required property var modelData
                                            required property int index
                                            item: modelData
                                            last: index === track.t.stations.length - 1
                                            colWidth: view.px(230)
                                        }
                                    }
                                }
                            }
                        }
                    }
                    // Loose items: their own row, each its own station with
                    // its fixes under it.
                    Item {
                        id: looseTrack
                        visible: view.loose.length > 0
                        width: wideTracks.width
                        height: visible ? looseFlow.implicitHeight + view.px(36) : 0
                        Rectangle { width: parent.width; height: 1; color: view.cRule }
                        Flow {
                            id: looseFlow
                            y: view.px(18)
                            width: parent.width
                            spacing: view.px(24)
                            Column {
                                id: looseHead
                                width: view.px(190)
                                spacing: view.px(6)
                                Text {
                                    text: qsTr("Loose items")
                                    color: view.cText
                                    font.pixelSize: view.px(15)
                                    font.weight: Font.DemiBold
                                    HoverHandler { id: looseHover }
                                    ToolTip.visible: looseHover.hovered
                                    ToolTip.delay: 600
                                    ToolTip.text: view.termTip("item") + "\n" + qsTr("Loose items aren't part of a stack.")
                                }
                                Text {
                                    objectName: "queueLooseCount"
                                    text: view.looseCount
                                    color: view.cSub
                                    font.pixelSize: view.px(12)
                                }
                                Rectangle { width: view.px(120); height: 3; radius: 2; color: view.cRule }
                            }
                            // Loose items wrap onto more rows rather than run off the edge.
                            Flow {
                                id: looseRow
                                width: Math.max(view.px(400), looseFlow.width - looseHead.width - looseFlow.spacing)
                                topPadding: 2
                                bottomPadding: 6
                                spacing: view.px(14)
                                property int dragIndex: -1
                                property int dropIndex: -1
                                Repeater {
                                    id: looseRepeater
                                    model: view.narrow || view.folded ? [] : view.loose
                                    delegate: StationColumn {
                                        id: looseStation
                                        required property var modelData
                                        required property int index
                                        item: modelData
                                        last: true
                                        colWidth: view.px(200)
                                        z: looseDrag.active ? 10 : 0
                                        transform: Translate {
                                            x: looseDrag.active ? looseDrag.translation.x : 0
                                            y: looseDrag.active ? looseDrag.translation.y : 0
                                        }
                                        showDrop: looseRow.dropIndex === index && looseRow.dragIndex !== index
                                        DragHandler {
                                            id: looseDrag
                                            target: null
                                            onActiveChanged: {
                                                if (active) { looseRow.dragIndex = looseStation.index; return }
                                                const before = looseRow.dropIndex
                                                looseRow.dragIndex = -1
                                                looseRow.dropIndex = -1
                                                if (before === looseStation.index || before === looseStation.index + 1) return
                                                const target = before >= 0 && before < view.loose.length ? "q:" + view.loose[before].id : ""
                                                view.moveUnit("q:" + looseStation.item.id, target)
                                            }
                                            onTranslationChanged: if (active) {
                                                // Rows wrap: the first item on a later row, or left
                                                // of the pointer's middle on its row, is where it lands.
                                                const xMid = looseStation.x + looseStation.width / 2 + translation.x
                                                // By the item itself, not the fixes under it, and by
                                                // how tall the row is, not each item on it: one with
                                                // fixes is much taller than its neighbours.
                                                const yMid = looseStation.y + Math.min(looseStation.height / 2, view.px(40))
                                                             + translation.y
                                                const bottoms = {}
                                                for (let i = 0; i < looseRepeater.count; ++i) {
                                                    const it = looseRepeater.itemAt(i)
                                                    if (it) bottoms[it.y] = Math.max(bottoms[it.y] || 0, it.y + it.height)
                                                }
                                                let to = looseRepeater.count
                                                for (let i = 0; i < looseRepeater.count; ++i) {
                                                    const it = looseRepeater.itemAt(i)
                                                    if (!it) continue
                                                    if (yMid < it.y
                                                        || (yMid < bottoms[it.y] && xMid < it.x + it.width / 2)) { to = i; break }
                                                }
                                                looseRow.dropIndex = to
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // Narrow: one line per stack (title, dots, n/m), then a line
                // per loose item; the fixes of each as one line under it
                // (FixBadge). Drag a line to reorder.
                Column {
                    id: narrowTracks
                    visible: view.narrow
                    width: parent.width
                    property int dragIndex: -1
                    property int dropIndex: -1
                    // Stacks then loose items, each a row: {kind, key, data}.
                    readonly property var rows: {
                        const out = []
                        if (!view.narrow || view.folded) return out
                        for (const t of view.tracks) out.push({ kind: "stack", key: "s:" + t.stack, t: t })
                        for (const l of view.loose) out.push({ kind: "item", key: "q:" + l.id, t: l })
                        return out
                    }
                    Repeater {
                        id: narrowRepeater
                        model: narrowTracks.rows
                        delegate: Item {
                            id: line
                            required property var modelData
                            required property int index
                            readonly property var r: modelData
                            readonly property bool isStack: r.kind === "stack"
                            readonly property bool open: isStack && !!view.expanded[r.t.stack]
                            readonly property var fixes: isStack ? view.trackFixes(r.t) : (r.t.fixes || [])
                            // Where the line's dots, title and count sit.
                            readonly property real mid: view.px(20)
                            // A station's width in the dots: its dot and the line
                            // on to the next.
                            readonly property real dotSize: 22 * 0.7
                            function stationWidth(i) { return dotSize + (i < r.t.stations.length - 1 ? view.px(8) : 0) }
                            readonly property real dotsWidth: {
                                let w = 0
                                if (isStack) for (let i = 0; i < r.t.stations.length; ++i) w += stationWidth(i)
                                return w
                            }
                            // Too narrow for the title beside the dots, count
                            // and Mark ready: the title gets its own line and
                            // the rest moves to a second one below it.
                            readonly property real besideWidth: isStack
                                ? dotsWidth + view.px(8) + count.implicitWidth
                                  + (trackReady.visible ? view.px(8) + trackReady.width + view.px(4) : view.px(4))
                                : 0
                            readonly property bool tight: isStack
                                && width - view.px(18) - besideWidth - view.px(8) < view.px(110)
                            readonly property real lowMid: tight ? mid + view.px(28) : mid
                            // Tight, and the dots leave no room on the second line (a
                            // track with many phases): the count and Mark ready sit
                            // beside the title where that leaves it readable.
                            readonly property bool crowded: tight
                                && view.px(18) + dotsWidth + view.px(8) + count.implicitWidth + view.px(8) + rightReserve > width
                            readonly property bool packed: crowded
                                && width - view.px(18) - view.px(8) - count.implicitWidth - rightReserve >= view.px(110)
                            // Else they go below the dots, the count on a line above
                            // Mark ready where even those two don't fit on one.
                            readonly property bool footed: crowded && !packed
                            readonly property bool footSplit: footed && trackReady.visible
                                && view.px(18) + count.implicitWidth + view.px(8) + rightReserve > width
                            readonly property real dotsBottom: dots.y + dots.height
                            readonly property real countMid: packed ? mid : !footed ? lowMid
                                : dotsBottom + view.px(8) + (trackReady.visible && !footSplit ? trackReady.height : count.height) / 2
                            readonly property real readyMid: footSplit ? countMid + count.height / 2 + view.px(6) + trackReady.height / 2
                                                                       : countMid
                            // What Mark ready (or the edge) takes on the right.
                            readonly property real rightReserve: trackReady.visible ? trackReady.width + view.px(12) : view.px(4)
                            width: narrowTracks.width
                            objectName: isStack ? "" : "queueLooseLine:" + r.t.id
                            height: head.height + (phases.visible ? phases.height : 0)
                            z: lineDrag.active ? 10 : 0
                            transform: Translate { y: lineDrag.active ? lineDrag.translation.y : 0 }
                            Rectangle { width: parent.width; height: 1; color: view.cRule }
                            Rectangle {
                                visible: narrowTracks.dropIndex === line.index && narrowTracks.dragIndex !== line.index
                                width: parent.width; height: 2; color: view.cNeeds
                            }
                            Item {
                                id: head
                                width: parent.width
                                // Grows with what wraps: a loose item's title, a track's dots.
                                readonly property real bodyHeight: !line.isStack ? Math.max(view.px(38), looseRow.height + view.px(16))
                                    : Math.max(view.px(40) + (line.tight ? view.px(28) : 0),
                                               line.dotsBottom + view.px(6),
                                               !line.footed ? 0
                                               : (trackReady.visible ? line.readyMid + trackReady.height / 2
                                                                     : line.countMid + count.height / 2) + view.px(8))
                                height: bodyHeight + (headFixes.visible ? headFixes.height : 0)
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.topMargin: 1
                                    visible: lineHover.hovered || (!line.isStack && view.selected === line.r.t.id)
                                    color: Qt.rgba(1, 1, 1, 0.04)
                                }
                                // A stack: a chevron that shows each phase, the
                                // title, then its dots, n/m and Mark ready on the right.
                                Item {
                                    visible: line.isStack
                                    anchors.fill: parent
                                    Item {
                                        id: chevron
                                        objectName: line.isStack ? "queueTrackExpand:" + line.r.t.stack : ""
                                        y: line.mid - height / 2
                                        width: view.px(18)
                                        height: view.px(24)
                                        Text {
                                            anchors.centerIn: parent
                                            text: "›"
                                            rotation: line.open ? 90 : 0
                                            Behavior on rotation { NumberAnimation { duration: 150; easing.type: Easing.OutQuad } }
                                            color: chevronHover.hovered ? view.cText : view.cSub
                                            font.pixelSize: view.px(17)
                                            font.weight: Font.DemiBold
                                        }
                                        HoverHandler { id: chevronHover; cursorShape: Qt.PointingHandCursor }
                                        Tap { onTapped: view.toggleExpanded(line.r.t.stack) }
                                        ToolTip.visible: chevronHover.hovered
                                        ToolTip.delay: 300
                                        ToolTip.text: line.open ? qsTr("Collapse") : qsTr("Expand: each phase")
                                    }
                                    Text {
                                        id: stackTitle
                                        objectName: line.isStack ? "queueTrackTitle:" + line.r.t.stack : ""
                                        x: chevron.width
                                        y: line.mid - height / 2
                                        width: Math.max(0, Math.min(implicitWidth,
                                            (line.packed ? count.x - view.px(8) : line.tight ? parent.width - view.px(4) : dots.x - view.px(8)) - x))
                                        Accessible.role: Accessible.StaticText
                                        Accessible.name: text  // whole, however it's elided
                                        HoverHandler { id: stackTitleHover }
                                        ToolTip.visible: stackTitleHover.hovered && truncated
                                        ToolTip.delay: 600
                                        ToolTip.text: text
                                        visible: width > 0
                                        text: line.isStack ? line.r.t.title : ""
                                        elide: Text.ElideRight
                                        color: view.cText
                                        font.pixelSize: view.px(13)
                                        font.weight: Font.DemiBold
                                    }
                                    // Beside the title: dots, count and Mark ready on the
                                    // right. Tight (the title on its own line): dots and
                                    // count start under the title, Mark ready stays right.
                                    // They wrap where one line can't hold them.
                                    Flow {
                                        id: dots
                                        readonly property real room: line.width - chevron.width - view.px(4)
                                        width: Math.min(line.dotsWidth, line.tight ? room : Infinity)
                                        x: line.tight ? chevron.width
                                                      : parent.width - line.rightReserve - count.implicitWidth - view.px(8) - line.dotsWidth
                                        y: line.lowMid - view.px(22 * 0.7) / 2
                                        spacing: 0
                                        Repeater {
                                            model: line.isStack ? line.r.t.stations : []
                                            // A station: its dot on the line, and the line
                                            // on to the next.
                                            delegate: Item {
                                                id: stn
                                                required property var modelData
                                                required property int index
                                                readonly property bool notLast: index < line.r.t.stations.length - 1
                                                width: line.stationWidth(index)
                                                height: stDot.height
                                                Rectangle {
                                                    visible: stn.notLast
                                                    x: stDot.width
                                                    y: stDot.height / 2 - 1
                                                    width: stn.width - stDot.width; height: 2
                                                    color: stn.modelData.role === "done" ? view.cDone : view.cEdge
                                                }
                                                Dot {
                                                    id: stDot
                                                    objectName: "queueTrackDot:" + stn.modelData.id
                                                    role: stn.modelData.role
                                                    kind: stn.modelData.dot
                                                    strong: stn.modelData.state === "ready" && !stn.modelData.waiting
                                                    scaleBy: 0.7
                                                    Rectangle {
                                                        anchors.centerIn: parent
                                                        width: parent.width + 4; height: width; radius: width / 2
                                                        color: "transparent"
                                                        border.width: 1.5
                                                        border.color: appTheme.accent
                                                        visible: view.selected === stn.modelData.id
                                                    }
                                                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                                                    // Its own tap (as each dot here): the
                                                    // line's handler below would open the current phase.
                                                    Tap { onTapped: view.rowTapped(stn.modelData) }
                                                    ToolTip.visible: dotHover.hovered
                                                    ToolTip.delay: 300
                                                    ToolTip.text: [stn.modelData.label, stn.modelData.id, stn.modelData.status].join(" · ")
                                                    HoverHandler { id: dotHover }
                                                }
                                            }
                                        }
                                    }
                                    // Done of the dots drawn; the tooltip counts the fixes too.
                                    Text {
                                        id: count
                                        objectName: line.isStack ? "queueTrackCount:" + line.r.t.stack : ""
                                        // On its own line, under the title or as far left as it needs to fit;
                                        // wider than the whole line, it wraps.
                                        width: Math.min(implicitWidth, line.width - view.px(4))
                                        wrapMode: Text.WordWrap
                                        x: line.footed ? Math.max(0, Math.min(chevron.width, line.width - view.px(4) - width))
                                            : line.tight && !line.packed ? chevron.width + dots.width + view.px(8)
                                                                         : parent.width - line.rightReserve - implicitWidth
                                        y: line.countMid - height / 2
                                        text: line.isStack ? line.r.t.stack + " · " + view.trackCountText(line.r.t) : ""
                                        color: view.cSub
                                        font.pixelSize: view.px(12)
                                        HoverHandler { id: countHover }
                                        ToolTip.visible: countHover.hovered
                                        ToolTip.delay: 300
                                        ToolTip.text: line.isStack ? view.trackCountTip(line.r.t) + "\n" + view.termTip("phase") : ""
                                    }
                                    QueueButton {
                                        id: trackReady
                                        objectName: line.isStack ? "queueTrackReady:" + line.r.t.stack : ""
                                        qv: view
                                        line: view.cRule; edge: view.cEdge
                                        shown: line.isStack && view.trackHasDrafts(line.r.t)
                                        size: 24
                                        anchors.right: parent.right
                                        anchors.rightMargin: view.px(4)
                                        maxWidth: line.width - view.px(4)
                                        y: line.readyMid - height / 2
                                        pending: line.isStack && !!view.readying[line.r.t.stack]
                                        reserveText: qsTr("Mark ready")
                                        text: pending ? qsTr("Marking\u2026") : reserveText
                                        onClicked: view.markReady(line.r.t.stack)
                                        ToolTip.visible: hovered
                                        ToolTip.delay: 600
                                        ToolTip.text: qsTr("Mark every draft on this track ready (Start runner starts them)")
                                    }
                                }
                                // Its fixes, or all of a folded track's: opened,
                                // each phase's are under its own row.
                                FixBadge {
                                    id: headFixes
                                    objectName: "queueFixBadge:" + (line.isStack ? line.r.t.stack : line.r.t.id)
                                    readonly property var station: line.isStack ? view.stationOfFix(line.r.t, sum.first) : line.r.t
                                    visible: line.fixes.length > 0 && !line.open
                                    x: line.isStack ? chevron.width : looseRow.textX
                                    y: head.bodyHeight - view.px(4)
                                    maxWidth: line.width - x - view.px(4)
                                    fixes: line.fixes
                                    opens: station ? station.id : ""
                                    of: line.isStack && station ? view.stationName(station.id) : ""
                                }
                                // A loose item: its dot and title (two lines, if it needs
                                // them), then its id, PR and status, with Mark ready on a
                                // draft beside them.
                                Item {
                                    id: looseRow
                                    visible: !line.isStack
                                    y: (head.bodyHeight - height) / 2
                                    width: parent.width
                                    height: lowY + (split ? looseStatus.height + view.px(4) + looseReady.height
                                                          : Math.max(looseStatus.height, looseReady.visible ? looseReady.height : 0))
                                    readonly property real gap: view.px(6)
                                    readonly property real textX: looseDot.width + gap
                                    readonly property real readyWidth: looseReady.visible ? looseReady.width + gap : 0
                                    // Below the title: the status beside the button, or over it when
                                    // that would leave too little of a long one.
                                    readonly property real lowWidth: width - textX - view.px(4)
                                    readonly property real lowStatus: lowWidth - readyWidth
                                    readonly property bool split: looseReady.visible
                                        && lowStatus < Math.min(looseStatus.implicitWidth, view.px(150))
                                    readonly property real lowY: looseTitle.height + view.px(4)
                                    Dot {
                                        id: looseDot
                                        y: (looseTitle.height / Math.max(1, looseTitle.lineCount) - height) / 2
                                        role: line.isStack ? "waiting" : line.r.t.role
                                        kind: line.isStack ? "ring" : line.r.t.dot
                                        strong: !line.isStack && line.r.t.state === "ready" && !line.r.t.waiting
                                        scaleBy: 0.7
                                    }
                                    Text {
                                        id: looseTitle
                                        objectName: line.isStack ? "" : "queueLooseTitle:" + line.r.t.id
                                        x: looseRow.textX
                                        width: looseRow.lowWidth
                                        text: line.isStack ? "" : line.r.t.title
                                        textFormat: Text.PlainText
                                        wrapMode: Text.Wrap
                                        maximumLineCount: 2
                                        elide: Text.ElideRight
                                        color: view.cText
                                        font.pixelSize: view.px(13)
                                        Accessible.role: Accessible.StaticText
                                        Accessible.name: text  // whole, however it's elided
                                        HoverHandler { id: looseTitleHover }
                                        ToolTip.visible: looseTitleHover.hovered && truncated
                                        ToolTip.delay: 600
                                        ToolTip.text: text
                                    }
                                    Text {
                                        id: looseStatus
                                        objectName: line.isStack ? "" : "queueLooseStatus:" + line.r.t.id
                                        x: looseRow.textX
                                        y: looseRow.lowY + (looseRow.split || !looseReady.visible ? 0 : (looseReady.height - height) / 2)
                                        width: Math.min(implicitWidth, looseRow.split ? looseRow.lowWidth : looseRow.lowStatus)
                                        elide: Text.ElideRight
                                        text: line.isStack ? "" : view.idLine(line.r.t, view.briefStatus(line.r.t))
                                        textFormat: Text.PlainText
                                        color: line.isStack ? view.cSub : view.tone(line.r.t.role)
                                        font.pixelSize: view.px(11)
                                        HoverHandler { id: looseStatusHover }
                                        ToolTip.visible: looseStatusHover.hovered
                                                         && (truncated || (!line.isStack && !!line.r.t.step))
                                        ToolTip.delay: 600
                                        ToolTip.text: line.isStack ? "" : view.idLine(line.r.t, line.r.t.status)
                                    }
                                    ReadyButton {
                                        id: looseReady
                                        item: line.isStack ? ({}) : line.r.t
                                        maxWidth: looseRow.width - view.px(4)
                                        x: looseRow.width - view.px(4) - width
                                        y: looseRow.lowY + (looseRow.split ? looseStatus.height + view.px(4) : 0)
                                    }
                                }
                                HoverHandler { id: lineHover; cursorShape: lineDrag.active ? Qt.ClosedHandCursor : Qt.PointingHandCursor }
                                TapHandler {
                                    id: lineTap
                                    onPressedChanged: view.linePressed = pressed
                                    onTapped: view.rowTapped(line.isStack ? view.trackPick(line.r.t) : line.r.t)
                                    Component.onDestruction: if (lineTap.pressed) view.linePressed = false
                                }
                                DragHandler {
                                    id: lineDrag
                                    target: null
                                    xAxis.enabled: false
                                    onActiveChanged: {
                                        if (active) { rowTimer.stop(); narrowTracks.dragIndex = line.index; return }
                                        const before = narrowTracks.dropIndex
                                        narrowTracks.dragIndex = -1
                                        narrowTracks.dropIndex = -1
                                        if (before === line.index || before === line.index + 1) return
                                        // Within its own kind: stacks among stacks, loose among loose.
                                        const rows = narrowTracks.rows
                                        const target = before >= 0 && before < rows.length && rows[before].kind === line.r.kind
                                                       ? rows[before].key : ""
                                        view.moveUnit(line.r.key, target)
                                    }
                                    onTranslationChanged: if (active) {
                                        const yMid = line.y + line.height / 2 + translation.y
                                        let to = narrowRepeater.count
                                        for (let i = 0; i < narrowRepeater.count; ++i) {
                                            const it = narrowRepeater.itemAt(i)
                                            if (it && yMid < it.y + it.height / 2) { to = i; break }
                                        }
                                        narrowTracks.dropIndex = to
                                    }
                                }
                            }
                            // Expanded: a row per phase, with Mark ready on a draft,
                            // and its fixes as one line under it.
                            Column {
                                id: phases
                                objectName: line.isStack ? "queueTrackPhases:" + line.r.t.stack : ""
                                visible: line.open
                                y: head.height
                                width: parent.width
                                bottomPadding: view.px(6)
                                TrackLead {
                                    x: view.px(22)
                                    width: phases.width - x - view.px(4)
                                    of: line.open ? line.r.t : null
                                }
                                Repeater {
                                    model: line.open ? line.r.t.stations : []
                                    delegate: Column {
                                        id: phaseCol
                                        required property var modelData
                                        required property int index
                                        width: phases.width
                                        PhaseRow { id: phaseRow; item: phaseCol.modelData; indent: view.px(22) }
                                        FixBadge {
                                            objectName: "queueFixBadge:" + phaseCol.modelData.id
                                            x: phaseRow.textsX
                                            maxWidth: phaseCol.width - x - view.px(4)
                                            fixes: phaseCol.modelData.fixes || []
                                            opens: phaseCol.modelData.id
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // The legend, under a rule.
                Rectangle {
                    visible: legend.visible
                    width: parent.width; height: 1; color: view.cRule
                }
                Legend {
                    id: legend
                    visible: !view.part && !view.narrow && (view.tracks.length > 0 || view.loose.length > 0)
                }
            }

            // --- Past runs ---------------------------------------------------------------------------
            // Nothing open: under the empty message, which scrolls with it.
            Item {
                visible: emptyState.visible && (view.part || view.past.length > 0)
                width: parent.width
                height: Math.max(0, emptyCol.anchors.topMargin + emptyCol.height + view.px(24)
                                    - (view.narrow ? mainCol.y : mainCol.spacing))
            }
            PastRuns {}
        }
    }

    // Nothing queued: one calm message near the top, like the other sidebar
    // panels' content, with + Add item and the other ways in, and the
    // no-checks note right under it; no runner, no counts, no sections. In
    // the wide view it sits under the header.
    Item {
        id: emptyState
        objectName: "queueEmptyState"
        visible: view.empty && view.showEmpty
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.topMargin: (view.narrow && !view.part ? 0 : mainCol.y + header.height) - mainFlick.contentY
        Column {
            id: emptyCol
            anchors.top: parent.top
            anchors.topMargin: view.px(view.narrow ? 40 : 48)
            anchors.horizontalCenter: parent.horizontalCenter
            width: Math.min(parent.width - 2 * view.px(view.narrow ? 32 : 40), view.px(400))
            spacing: view.px(16)
            Item {  // three stops on a line, the last two still to come
                anchors.horizontalCenter: parent.horizontalCenter
                width: view.px(48); height: view.px(14)
                readonly property real d: view.px(14)
                Rectangle {
                    x: 0; y: (parent.height - height) / 2
                    width: parent.d; height: width; radius: width / 2
                    color: "transparent"; border.width: 2; border.color: view.cMuted
                }
                Rectangle { x: parent.d + view.px(1); y: (parent.height - height) / 2; width: view.px(3); height: 2; color: view.cBorder }
                Dot {
                    x: parent.d + view.px(5); y: (parent.height - height) / 2
                    width: parent.d; height: parent.d  // the core is centred in these
                    role: "draft"; kind: "dashed"; scaleBy: parent.d / 14
                }
                Rectangle { x: 2 * parent.d + view.px(6); y: (parent.height - height) / 2; width: view.px(3); height: 2; color: view.cBorder }
                Dot {
                    x: 2 * parent.d + view.px(10); y: (parent.height - height) / 2
                    width: parent.d; height: parent.d
                    role: "draft"; kind: "dashed"; scaleBy: parent.d / 14
                }
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                text: qsTr("Nothing queued here yet")
                color: view.cText
                font.pixelSize: view.px(17)
                font.weight: Font.DemiBold
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                lineHeight: 1.2
                text: qsTr("Queue work and Cortland runs it in the background, one worktree per item, then brings each result back for your review.")
                color: view.cSub
                font.pixelSize: view.px(13)
                HoverHandler { id: emptyTermsHover }
                ToolTip.visible: emptyTermsHover.hovered
                ToolTip.delay: 600
                ToolTip.text: view.termTip("item") + "\n" + view.termTip("stack")
            }
            // Planning with an agent first: it reads the code and proposes,
            // and its plan shows here as a preview to change or add.
            Column {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: view.px(10)
                QueueButton {
                    objectName: "queuePlanWithAgent"
                    qv: view
                    anchors.horizontalCenter: parent.horizontalCenter
                    size: 38
                    primary: true
                    text: qsTr("Plan work with an agent")
                    onClicked: view.planWithAgent()
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Opens an agent in this repository. Tell it what you want done: it reads the code, asks what's yours to decide, and proposes a plan you preview here before anything is queued.")
                }
                QueueButton {
                    objectName: "queueEmptyAdd"
                    qv: view
                    anchors.horizontalCenter: parent.horizontalCenter
                    size: 32
                    text: qsTr("+ Add item")
                    onClicked: view.addItem()
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Write a spec yourself, from a template")
                }
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                lineHeight: 1.2
                textFormat: Text.StyledText
                text: qsTr("or ask an agent in any pane to %1,<br>or drop a .md file into %2")
                        .arg("<font color='" + view.cText + "'>“" + qsTr("queue this") + "”</font>")
                        .arg("<font face='" + view.mono + "'>.cortland/queue/</font>")
                color: view.cSub
                font.pixelSize: view.px(12)
            }
            // An agent here without Cortland's integration has no queue skill
            // (agentinstaller.cpp installs cortland-queue with it): asked to
            // queue something, it wouldn't know how. Say so, and offer the install.
            Column {
                id: noSkill
                objectName: "queueNoSkill"
                readonly property var missing: {
                    if (typeof agentInstaller === "undefined" || !agentInstaller) return []
                    const out = []
                    for (const a of agentInstaller.agents)
                        if (a.detected && !a.installed) out.push(a)
                    return out
                }
                width: parent.width
                spacing: view.px(6)
                visible: missing.length > 0
                Text {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    text: qsTr("Cortland's integration isn't installed for %1: asked to queue something there, it won't know how.")
                            .arg(noSkill.missing.map(a => a.name).join(", "))
                    color: view.cSub
                    font.pixelSize: view.px(12)
                }
                Repeater {
                    model: noSkill.missing
                    QueueButton {
                        required property var modelData
                        objectName: "queueInstall_" + modelData.id
                        anchors.horizontalCenter: parent.horizontalCenter
                        qv: view
                        size: 26
                        text: qsTr("Install for %1").arg(modelData.name)
                        onClicked: agentInstaller.install(modelData.id)
                        ToolTip.visible: hovered
                        ToolTip.delay: 600
                        ToolTip.text: qsTr("Adds Cortland's hooks and skills to %1, as Preferences > Agents does. Agents already open pick them up when restarted.").arg(modelData.name)
                    }
                }
            }
            Text {  // what went wrong, if something did
                width: parent.width
                visible: text.length > 0
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                text: view.part || view.drawerOpen || view.reviewOpen ? "" : view.notice
                color: view.noticeIsError ? view.cDanger : view.cSub
                font.pixelSize: view.px(12)
            }
            ChecksNote {
                id: emptyChecks
                visible: view.empty && view.noChecks
                width: parent.width
            }
        }
    }

    // Past runs: a folded section under the tracks (under the empty message
    // when nothing is open), a run per row, newest first: its title, phases
    // done, date, branch and PR. Wide shows each run's phases with their
    // review, sign-off and fixes; narrow shows them when a run is opened.
    // A phase or item opens its drawer read only.
    component PastRuns: Column {
        id: pastSec
        objectName: "queuePastSection"
        visible: !view.part && view.hasRoot && view.past.length > 0
        width: parent ? parent.width : 0
        spacing: view.px(view.narrow ? 4 : 8)
        QueuePastHead {
            qv: view
            count: view.past.length
            open: view.pastOpen
            onToggled: view.pastOpen = !view.pastOpen
        }
        Repeater {
            model: view.pastOpen ? view.past : []
            delegate: PastRun {
                required property var modelData
                r: modelData
            }
        }
    }
    // One of them; on the page its line under the title starts with its
    // repository.
    component PastRun: Column {
        id: run
        property var r: ({})
        readonly property bool isStack: r.kind === "stack"
        readonly property bool open: !view.narrow || !!view.pastExpanded[r.id]
        objectName: "queuePastRun:" + r.id
        width: parent ? parent.width : 0
        spacing: view.px(2)
        // The run: a dot, its title, and what it came to.
        Item {
            width: parent.width
            height: Math.max(runTitleCol.implicitHeight, view.px(24)) + view.px(8)
            Rectangle {
                anchors.fill: parent
                visible: runHover.hovered
                color: Qt.rgba(1, 1, 1, 0.04)
                radius: view.px(4)
            }
            Dot {
                id: runDot
                x: view.px(2)
                y: view.px(4) + (view.px(18) - height) / 2
                role: view.pastRole(run.r)
                kind: role === "done" ? "filled" : "ring"
                scaleBy: 0.7
            }
            Column {
                id: runTitleCol
                x: runDot.x + runDot.width + view.px(8)
                y: view.px(4)
                width: parent.width - x - view.px(4)
                spacing: view.px(2)
                Row {  // a stack's id stays whole beside its title
                    width: parent.width
                    Text {
                        width: Math.min(implicitWidth, parent.width - runId.width)
                        text: run.r.title || ""
                        elide: Text.ElideRight
                        color: view.cText
                        font.pixelSize: view.px(13)
                        font.weight: Font.DemiBold
                    }
                    Text {
                        id: runId
                        objectName: "queuePastRunId:" + run.r.id
                        width: run.isStack ? implicitWidth : 0
                        visible: run.isStack
                        text: " · " + run.r.id
                        color: view.cSub
                        font.pixelSize: view.px(13)
                    }
                }
                Text {
                    objectName: "queuePastRunMeta:" + run.r.id
                    width: parent.width
                    text: (view.repoLabel ? view.repoLabel + " · " : "") + view.pastMeta(run.r)
                    elide: Text.ElideRight
                    color: view.cSub
                    font.pixelSize: view.px(12)
                }
            }
            HoverHandler { id: runHover; cursorShape: Qt.PointingHandCursor }
            Tap {
                onTapped: {
                    if (!run.isStack) view.selectPast(run.r.id)
                    else if (view.narrow) view.togglePast(run.r.id)
                }
            }
        }
        // Its phases, each with its review and sign-off, and fixes under them.
        Column {
            visible: run.isStack && run.open
            width: parent.width
            Repeater {
                model: run.isStack && run.open ? run.r.stations : []
                delegate: Column {
                    id: pastPhase
                    required property var modelData
                    required property int index
                    width: parent.width
                    PastRow { item: pastPhase.modelData; fix: !!item.is_fix; indent: view.px(26) }
                    Repeater {
                        model: pastPhase.modelData.fixes || []
                        delegate: PastRow {
                            required property var modelData
                            item: modelData
                            fix: true
                            indent: view.px(26 + 18 * Math.min(3, modelData.depth || 1))
                        }
                    }
                }
            }
        }
        // The branch it left (for the PR) and the PR.
        Flow {
            visible: run.open && (!!run.r.branch || !!run.r.pr)
            x: view.px(26)
            width: parent.width - x
            spacing: view.px(14)
            topPadding: view.px(2)
            bottomPadding: view.px(8)
            Item {
                objectName: "queuePastBranch:" + run.r.id
                readonly property alias text: branchText.text
                visible: !!run.r.branch
                width: branchText.width
                height: branchText.implicitHeight
                Text {
                    id: branchText
                    width: Math.min(implicitWidth, run.width - view.px(26))
                    elide: Text.ElideMiddle
                    text: run.r.branch || ""
                    color: branchHover.hovered ? view.cText : view.cSub
                    font.family: view.mono
                    font.pixelSize: view.px(12)
                }
                HoverHandler { id: branchHover; cursorShape: Qt.PointingHandCursor }
                Tap { onTapped: view.copyBranch(run.r.branch) }
                ToolTip.visible: branchHover.hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Copy the branch name")
            }
            Item {
                objectName: "queuePastPr:" + run.r.id
                visible: !!run.r.pr
                width: prText.implicitWidth
                height: prText.implicitHeight
                Text {
                    id: prText
                    text: qsTr("Pull request ↗")
                    color: prHover.hovered ? view.cText : view.cRunning
                    font.pixelSize: view.px(12)
                }
                HoverHandler { id: prHover; cursorShape: Qt.PointingHandCursor }
                Tap { onTapped: Qt.openUrlExternally(run.r.pr) }
                ToolTip.visible: prHover.hovered
                ToolTip.delay: 300
                ToolTip.text: run.r.pr || ""
            }
        }
    }
    // A past run's phase or fix: its dot, label and what became of it; wide,
    // its review and the reviewer's sign-off under it. A tap opens its drawer
    // read only.
    component PastRow: Item {
        id: pastRow
        property var item: ({})
        property bool fix: false
        property real indent: 0
        objectName: "queuePastRow:" + (item.id || "")
        width: parent ? parent.width : 0
        height: pastRowCol.implicitHeight + view.px(8)
        Rectangle {
            anchors.fill: parent
            visible: pastRowHover.hovered || (view.pastSelected && view.selected === pastRow.item.id)
            color: Qt.rgba(1, 1, 1, 0.04)
            radius: view.px(4)
        }
        Spur {
            visible: pastRow.fix
            x: pastRow.indent - width - view.px(2)
            y: view.px(4) + view.px(9) - 13.25
        }
        Dot {
            id: pastRowDot
            x: pastRow.indent
            y: view.px(4) + (view.px(18) - height) / 2
            role: pastRow.item.role || "done"
            kind: pastRow.item.dot || "filled"
            scaleBy: pastRow.fix ? 0.55 : 0.7
        }
        Column {
            id: pastRowCol
            x: pastRowDot.x + pastRowDot.width + view.px(6)
            y: view.px(4)
            width: parent.width - x - view.px(4)
            spacing: view.px(1)
            // Its label, then its id, PR and review under it.
            Text {
                width: parent.width
                text: pastRow.fix ? view.fixHeading(pastRow.item) : (pastRow.item.label || pastRow.item.title || "")
                elide: Text.ElideRight
                color: pastRow.item.state === "dropped" ? view.cSub : view.cText
                font.pixelSize: view.px(12)
                font.weight: pastRow.fix ? Font.Normal : Font.Medium
                font.strikeout: pastRow.item.state === "dropped"
            }
            Text {
                objectName: "queuePastRowLine:" + (pastRow.item.id || "")
                width: parent.width
                text: view.idLine(pastRow.item, view.pastReviewLine(pastRow.item))
                elide: Text.ElideRight
                color: view.cSub
                font.pixelSize: view.px(11)
            }
            Text {  // the reviewer's sign-off
                visible: !view.narrow && !!pastRow.item.verdict_text
                width: parent.width
                text: pastRow.item.verdict_text || ""
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                maximumLineCount: 2
                elide: Text.ElideRight
                color: view.cMuted
                font.pixelSize: view.px(11)
            }
        }
        HoverHandler { id: pastRowHover; cursorShape: Qt.PointingHandCursor }
        Tap { onTapped: view.selectPast(pastRow.item.id) }
    }

    // A station: its dot and the line on to the next, its title and status,
    // and its fix items on spurs below.
    component StationColumn: Item {
        id: station
        objectName: "queueStation:" + (item.id || "")
        property var item: ({})
        property bool last: true
        property real colWidth: 230
        property color edge: view.cEdge
        property bool showDrop: false
        width: colWidth
        height: stationCol.implicitHeight
        Rectangle {
            visible: station.showDrop
            x: -6; width: 2; height: parent.height; color: view.cNeeds
        }
        Column {
            id: stationCol
            width: parent.width
            spacing: view.px(10)
            Item {
                width: parent.width
                height: 22
                Item {
                    id: hit
                    width: 22; height: 22
                    scale: dotHover.hovered ? 1.15 : 1
                    Behavior on scale { NumberAnimation { duration: 150; easing.type: Easing.OutQuad } }
                    Rectangle {  // selected
                        anchors.centerIn: parent
                        width: 30; height: 30; radius: 15
                        color: "transparent"
                        border.width: 2
                        border.color: appTheme.accent
                        visible: !!station.item.id && view.selected === station.item.id
                    }
                    Dot {
                        anchors.centerIn: parent
                        role: station.item.role || "waiting"
                        kind: station.item.dot || "ring"
                        strong: station.item.state === "ready" && !station.item.waiting
                    }
                    HoverHandler { id: dotHover; cursorShape: station.item.id ? Qt.PointingHandCursor : Qt.ArrowCursor }
                    Tap { enabled: !!station.item.id; onTapped: view.rowTapped(station.item) }
                }
                Rectangle {
                    visible: !station.last
                    x: 22 + 6
                    y: 10
                    width: parent.width - 22 - 12
                    height: 2
                    color: station.item.role === "done" ? view.cDone : station.edge
                }
            }
            Column {
                width: parent.width - view.px(16)
                spacing: 3
                Text {
                    width: parent.width
                    text: station.item.is_fix ? view.fixHeading(station.item) : (station.item.label || station.item.title || "")
                    color: view.cText
                    wrapMode: Text.WordWrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                    font.pixelSize: view.px(13)
                    font.weight: Font.Medium
                }
                Text {
                    width: parent.width
                    objectName: "queueStationStatus:" + (station.item.id || "")
                    text: view.idLine(station.item, station.item.status)
                    textFormat: Text.PlainText  // a proposal's is an agent's command
                    color: view.tone(station.item.role)
                    wrapMode: Text.WordWrap
                    maximumLineCount: view.statusLines(station.item)
                    elide: Text.ElideRight
                    font.pixelSize: view.px(12)
                }
                Text {  // a fix on its own: when it runs
                    width: parent.width
                    visible: text.length > 0
                    wrapMode: Text.WordWrap
                    text: station.item.timing || ""
                    textFormat: Text.PlainText
                    color: view.cSub
                    font.pixelSize: view.px(11)
                }
                ReadyButton { item: station.item }
                HoverHandler { cursorShape: station.item.id ? Qt.PointingHandCursor : Qt.ArrowCursor }
                Tap { enabled: !!station.item.id; onTapped: view.rowTapped(station.item) }
            }
            Column {
                visible: (station.item.fixes || []).length > 0
                width: parent.width
                Repeater {
                    model: view.fixRows(station.item.fixes)
                    delegate: Item {
                        id: fixRow
                        required property var modelData
                        required property int index
                        readonly property var fix: modelData.fix
                        objectName: "queueFix:" + fix.id
                        width: parent.width
                        height: fixCol.y + fixCol.implicitHeight + view.px(8)
                        FixLines {
                            id: fixLines
                            row: fixRow.modelData
                            height: parent.height
                            x0: 11  // the station's dot's middle
                            dotY: fixCol.y + fixTitle.firstLineHeight / 2
                            dotR: 7
                            lead: fixRow.index === 0 ? stationCol.spacing - 3 : 0
                        }
                        Dot {
                            id: fixDot
                            x: fixLines.x0 + fixRow.modelData.depth * fixLines.step - width / 2
                            y: fixLines.dotY - height / 2
                            role: fixRow.fix.role
                            kind: fixRow.fix.dot
                            strong: fixRow.fix.state === "ready" && !fixRow.fix.waiting
                            scaleBy: 0.7
                            Rectangle {  // selected
                                anchors.centerIn: parent
                                width: 20; height: 20; radius: 10
                                color: "transparent"
                                border.width: 2
                                border.color: appTheme.accent
                                visible: view.selected === fixRow.fix.id
                            }
                            HoverHandler { cursorShape: Qt.PointingHandCursor }
                            Tap { onTapped: view.rowTapped(fixRow.fix) }
                        }
                        Column {
                            id: fixCol
                            x: fixDot.x + fixDot.width + 3
                            y: 6
                            width: parent.width - x - 4
                            spacing: 2
                            Text {
                                id: fixTitle
                                readonly property real firstLineHeight: lineCount > 0 ? implicitHeight / lineCount : implicitHeight
                                width: parent.width
                                wrapMode: Text.Wrap
                                text: view.fixName(fixRow.fix)
                                textFormat: Text.PlainText
                                color: view.cText
                                font.pixelSize: view.px(12)
                                font.weight: Font.Medium
                            }
                            Text {
                                width: parent.width
                                wrapMode: Text.WordWrap
                                maximumLineCount: view.statusLines(fixRow.fix)
                                elide: Text.ElideRight
                                objectName: "queueFixStatus:" + fixRow.fix.id
                                text: view.idLine(fixRow.fix, view.fixStatus(fixRow.fix))
                                textFormat: Text.PlainText
                                color: view.tone(fixRow.fix.role)
                                font.pixelSize: view.px(11)
                            }
                            Text {  // when it runs: where it sits in the stack, not under what it fixes
                                objectName: "queueFixTiming:" + fixRow.fix.id
                                width: parent.width
                                visible: text.length > 0
                                wrapMode: Text.WordWrap
                                text: fixRow.fix.timing || ""
                                textFormat: Text.PlainText
                                color: view.cSub
                                font.pixelSize: view.px(11)
                            }
                            ReadyButton { item: fixRow.fix }
                            HoverHandler { id: fixHover; cursorShape: Qt.PointingHandCursor }
                            Tap { onTapped: view.rowTapped(fixRow.fix) }
                        }
                        ToolTip.visible: fixHover.hovered && !!fixRow.fix.depth
                        ToolTip.delay: 600
                        ToolTip.text: !fixRow.fix.depth ? "" : station.item.stack ? view.fixTip(station.item, 0, fixRow.fix)
                                                                                : view.looseFixTip(fixRow.fix)
                    }
                }
            }
        }
    }

    // An expanded compact track's row (QueueView's narrow tracks): a phase (or
    // a fix standing on its own), its dot, title and status, a draft fix's
    // timing, and Mark ready on a draft. A tap opens it (rowTapped).
    component PhaseRow: Item {
        id: pr
        property var item: ({})
        property real indent: 0
        objectName: "queueTrackRow:" + (item.id || "")
        width: parent ? parent.width : 0
        // Under the title: its id, PR and status, with the button beside them,
        // or below when that would leave them too little room.
        readonly property real textsX: prDot.x + prDot.width + view.px(6)
        readonly property real lowWidth: width - textsX - view.px(4)
        readonly property real statusRoom: lowWidth - (prReady.visible ? prReady.width + view.px(8) : 0)
        readonly property bool split: prReady.visible && statusRoom < Math.min(prStatus.implicitWidth, view.px(150))
        readonly property real lowY: prTexts.y + prTexts.height + view.px(2)
        readonly property real lineHeight: split || !prReady.visible ? prStatus.height : Math.max(prStatus.height, prReady.height)
        height: lowY + lineHeight + (split ? prReady.height + view.px(4) : 0) + view.px(4)
        Rectangle {
            anchors.fill: parent
            visible: prHover.hovered || view.selected === pr.item.id
            color: Qt.rgba(1, 1, 1, 0.04)
        }
        Dot {
            id: prDot
            x: pr.indent
            anchors.verticalCenter: parent.verticalCenter
            role: pr.item.role || "waiting"
            kind: pr.item.dot || "ring"
            strong: pr.item.state === "ready" && !pr.item.waiting
            scaleBy: 0.7
        }
        Column {
            id: prTexts
            x: pr.textsX
            y: view.px(4)
            width: Math.max(0, pr.lowWidth)
            Text {
                id: prTitle
                objectName: "queueTrackRowTitle:" + (pr.item.id || "")
                width: parent.width
                text: pr.item.is_fix ? view.fixHeading(pr.item) : (pr.item.label || pr.item.title || "")
                textFormat: Text.PlainText
                elide: Text.ElideRight
                color: view.cText
                font.pixelSize: view.px(12)
                font.weight: Font.Medium
            }
            Text {
                objectName: "queueTrackTiming:" + (pr.item.id || "")
                width: parent.width
                visible: text.length > 0
                text: pr.item.timing || ""
                textFormat: Text.PlainText
                wrapMode: Text.WordWrap
                color: view.cSub
                font.pixelSize: view.px(11)
            }
        }
        Text {
            id: prStatus
            objectName: "queueTrackRowStatus:" + (pr.item.id || "")
            x: pr.textsX
            y: pr.lowY + (pr.split ? 0 : (pr.lineHeight - height) / 2)
            width: Math.min(implicitWidth, pr.split ? pr.lowWidth : pr.statusRoom)
            elide: Text.ElideRight
            text: view.idLine(pr.item, view.briefStatus(pr.item))
            textFormat: Text.PlainText
            color: view.tone(pr.item.role)
            font.pixelSize: view.px(11)
            HoverHandler { id: prStatusHover }
            ToolTip.visible: prStatusHover.hovered && (truncated || !!pr.item.step)
            ToolTip.delay: 600
            ToolTip.text: view.idLine(pr.item, pr.item.status)
        }
        ReadyButton {
            id: prReady
            item: pr.item
            maxWidth: pr.width - view.px(4)
            x: pr.split ? Math.min(pr.textsX, pr.width - view.px(4) - width) : pr.width - view.px(4) - width
            y: pr.lowY + (pr.split ? prStatus.height + view.px(4) : (pr.lineHeight - height) / 2)
        }
        HoverHandler { id: prHover; cursorShape: Qt.PointingHandCursor }
        Tap { onTapped: view.rowTapped(pr.item) }
    }

    // What an action said, when its line at the top is scrolled out of sight:
    // at the bottom, so a button further down never seems to do nothing. A
    // tap puts it away.
    Rectangle {
        objectName: "queueNoticeFloat"
        parent: view.noticeHost || view
        visible: view.part ? view.notice.length > 0 && !view.drawerOpen && !view.reviewOpen
                           : notesCol.showNotice && mainFlick.contentY > mainCol.y + notesCol.y + noticeLine.y
        x: view.part ? 0 : mainCol.x
        width: view.part ? parent.width : mainCol.width
        height: floatText.implicitHeight + 2 * view.px(11)
        // On the page they stack, one of each repository that says something.
        anchors.bottom: view.part ? undefined : parent.bottom
        anchors.bottomMargin: view.px(12)
        radius: view.px(10)
        color: view.cNote
        border.width: 1
        border.color: view.noticeIsError ? view.cDanger : view.cBorder
        Text {
            id: floatText
            objectName: "queueNoticeText"
            x: view.px(12); y: view.px(11)
            width: parent.width - 2 * x
            text: (view.part && view.repoLabel ? view.repoLabel + ": " : "") + view.notice
            color: view.noticeIsError ? view.cDanger : view.cText
            wrapMode: Text.WordWrap
            font.pixelSize: view.px(12)
        }
        Tap { onTapped: view.say("", false) }
    }

    // --- the detail drawer -----------------------------------------------------------------------------
    QueueDrawer {
        id: drawer
        parent: view.frame
        queueView: view
        width: view.drawerWidth
        height: view.frame.height
        // As in the mock: it slides 24 px in from the right as it fades in.
        x: view.frame.width - width + (view.drawerOpen ? 0 : 24)
        opacity: view.drawerOpen ? 1 : 0
        visible: opacity > 0
        Behavior on x { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
        Behavior on opacity { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
    }

    // --- Change lead… ------------------------------------------------------------------------------
    QueueLeadPicker {
        id: leadPicker
        parent: view.frame
        qv: view
    }

    // --- the review box ----------------------------------------------------------------------------
    QueueReviewBox {
        id: reviewBox
        parent: view.frame
        queueView: view
        anchors.fill: parent
    }

    // --- its pictures, over the whole window --------------------------------------------------------
    QueuePictureViewer {
        id: pictureViewer
        qv: view
    }
    onDetailChanged: if (detail.id === selected) pictureViewer.update(evidenceImages(detail))
    onSelectedChanged: pictureViewer.close()
    onVisibleChanged: if (!visible) pictureViewer.close()
}
