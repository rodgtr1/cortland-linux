import QtQuick
import QtQuick.Controls
import Cortland

// The queue full width (docs/queue.md, "Every repository on one page"): what
// needs you in every repository in one grid, then a section for each with its
// runner, + Add, tracks and loose items, then their past runs.
//
// With two or more repositories each section is a panel, folded or not.
//
// Each repository has a QueueView of its own (a `part`), whose directory never
// changes. It draws its section, and makes the cards, proposed plans and past
// runs that show here among the others', so what's pressed on any of them, and
// whatever follows from an answer that comes later, goes to that repository.
// Nothing here follows the focused pane.
//
// What's shown is kept by key and changed one piece at a time, so an update in
// one repository makes nothing anew in another.
FocusScope {
    id: page

    // What the page was opened for: that repository comes first.
    property string directory: ""
    property bool shown: true

    // The QueueViews, in the page's order; the first is `directory`'s.
    property var views: []
    readonly property var home: views.length > 0 ? views[0] : null
    // The one whose drawer or review box is open, else the first.
    readonly property var view: views.find(v => v.selected.length > 0) || home
    readonly property bool drawerOpen: views.some(v => v.drawerOpen)
    readonly property alias overview: overview
    readonly property string workingDirectory: (home && home.at) || directory
    readonly property bool narrow: width < 620
    readonly property bool nothingOpen: views.length === 1 && home.empty && (overview.loaded || overview.error.length > 0)

    signal openFile(string path)
    signal goToPane(string paneId)
    signal openWorkers(string title, var paneIds, var done)
    signal openDiff(string worktree, string base)
    signal openAgent(string directory, var argv, string title)
    signal activated()

    // --- the look, as QueueView's -------------------------------------------------------------------
    readonly property real s: config.sidebarTextScale
    function px(n) { return Math.round(n * s) }
    readonly property color cText: appTheme.foreground
    readonly property color cSub: appTheme.subtext0
    readonly property color cMuted: appTheme.overlay0
    readonly property color cLine: appTheme.surface0
    // A press anywhere on the page: until it's let go no queue is refreshed, so
    // nothing moves away under it.
    property bool pressing: false
    function press(on) {
        pressing = on
        if (on) activated()
    }
    readonly property bool holding: pressing || views.some(v => v.pressing)
    onHoldingChanged: if (!holding) Qt.callLater(sync)

    // --- which repositories, in what order ----------------------------------------------------------
    // A queue's repository, as cortlandd has it, else the folder it was opened with.
    function viewFor(dir) { return views.find(v => v.directory === dir || v.at === dir) || null }
    // Something is open in it or on its way: it stays until that's done.
    function busy(v) { return v.selected.length > 0 || !!v.opening || v.working || v.notice.length > 0 }
    function known(root) { return overview.repos.some(r => r.root === root) }
    // Nothing is left open there, or its folder is gone. One that can't be read
    // now stays, and says so.
    function over(v) {
        return !busy(v) && (!v.directory || v.empty || v.model.noRepository || (v.model.error.length > 0 && !v.wasRead))
    }
    function before(a, b) {
        const x = a.split("/").pop().toLowerCase(), y = b.split("/").pop().toLowerCase()
        return x !== y ? x < y : a < b
    }
    function sync() {
        if (holding) return
        let first = viewFor(directory)
        if (!first) { add(directory); first = viewFor(directory) }
        // Before the first has said which repository it's in, that one isn't
        // taken for another.
        const inside = root => !first.model.loaded && directory.startsWith(root + "/")
        for (const r of overview.repos) if (!viewFor(r.root) && !inside(r.root)) add(r.root)
        for (const v of views.slice()) {
            if (v === first) continue
            if ((v.at === first.at && !busy(v)) || (overview.loaded && !known(v.at) && over(v))) drop(v)
        }
        order(first)
    }
    function add(dir) {
        parts.append({ dir: dir })
        look()
    }
    function drop(v) {
        // Its cards go first: they're made of it.
        views = views.filter(x => x !== v)
        for (let i = 0; i < parts.count; ++i) if (repeater.itemAt(i) === v) { parts.remove(i); break }
    }
    function order(first) {
        const want = views.filter(v => v !== first).sort((a, b) => before(a.at, b.at) ? -1 : 1)
        want.unshift(first)
        for (let i = 0; i < want.length; ++i) {
            let from = i
            while (from < parts.count && repeater.itemAt(from) !== want[i]) ++from
            if (from !== i) parts.move(from, i, 1)
        }
        look()
    }
    function look() {
        const now = []
        for (let i = 0; i < repeater.count; ++i) if (repeater.itemAt(i)) now.push(repeater.itemAt(i))
        if (now.length !== views.length || now.some((v, i) => v !== views[i])) views = now
    }
    readonly property var labels: overview.labels(views.map(v => v.at))
    onDirectoryChanged: Qt.callLater(sync)
    Component.onCompleted: sync()

    // --- folded to compact rows -----------------------------------------------------------------------
    // By repository, kept over a restart. One not known yet is open.
    QueueFolds { id: folds }
    readonly property var foldable: views.filter(v => v.listed)
    readonly property bool allFolded: foldable.length > 0 && foldable.every(v => v.folded)

    // One drawer or review box at a time.
    function only(v) { for (const x of views) if (x !== v && (x.selected || x.opening)) x.closeDrawer() }
    // An item (or a stack, or accepted work) of any repository, by its root.
    function openItem(root, id) {
        if (!viewFor(root)) add(root)
        const v = viewFor(root)
        only(v)
        v.openFor(id)
        sync()
    }
    function addItem() { home.addItem() }
    Keys.onEscapePressed: (event) => {
        if (view && (view.drawerOpen || view.reviewOpen)) view.closeDrawer()
        else event.accepted = false
    }

    QueueOverview {
        id: overview
        active: page.shown && page.visible && config.queueEnabled
        held: page.holding
        onReposChanged: Qt.callLater(page.sync)
        onChanged: Qt.callLater(page.sync)
    }

    // --- what shows, among all of them --------------------------------------------------------------
    // {key, v, value}: a queue's cards (or plans, or past runs), each known by
    // its key as the queues change.
    function gather(kind, list) {
        const out = []
        for (const v of views)
            for (const x of list(v)) out.push({ key: [v.directory, kind(x), x.id].join("\n"), v: v, value: x })
        return out
    }
    // An open PR that needs nothing of you comes after what does.
    readonly property var cards: {
        const all = gather(n => n.role + (n.kind === "Unsent" ? "!" : ""), v => v.hasRoot ? v.needs : [])
        const quiet = c => !!c.value.next && c.value.next.status === "published"
        return all.filter(c => !quiet(c)).concat(all.filter(quiet))
    }
    readonly property var plans: gather(() => "plan", v => v.hasRoot ? v.proposals : [])
    readonly property var past: {
        const all = gather(() => "past", v => v.hasRoot ? v.past : [])
        const at = p => Date.parse(p.value.finished || "") || 0
        return all.map((p, i) => ({ p: p, i: i })).sort((a, b) => at(b.p) - at(a.p) || a.i - b.i).map(x => x.p)
    }
    property bool pastOpen: false
    readonly property var counts: {
        const sum = {}
        for (const v of views) for (const k in v.counts) sum[k] = (sum[k] || 0) + (v.counts[k] || 0)
        return sum
    }
    readonly property int needsYou: overview.loaded ? overview.needsYou : views.reduce((n, v) => n + v.model.attention, 0)

    // The pieces of `entries`, each made by its own queue (`piece`, one of
    // QueueView's) with its entry's value as `prop`, and kept while it's there.
    component Pieces: Repeater {
        id: pieces
        property var entries: []
        property string piece
        property string prop
        property real pieceWidth: 0
        property var byKey: ({})
        onEntriesChanged: update()
        Component.onCompleted: update()
        function update() {
            const now = {}
            for (const e of entries) now[e.key] = e
            byKey = now
            for (let i = keys.count - 1; i >= 0; --i) if (!now[keys.get(i).key]) keys.remove(i)
            for (let i = 0; i < entries.length; ++i) {
                const key = entries[i].key
                let from = i
                while (from < keys.count && keys.get(from).key !== key) ++from
                if (from === keys.count) keys.insert(i, { key: key })
                else if (from !== i) keys.move(from, i, 1)
            }
        }
        model: ListModel { id: keys }
        delegate: Item {
            id: slot
            required property string key
            property var value: ({})
            property Item made: null
            width: pieces.pieceWidth
            height: made ? made.height : 0
            function take() { if (pieces.byKey[key]) value = pieces.byKey[key].value }
            Connections {
                target: pieces
                function onByKeyChanged() { slot.take() }
            }
            Component.onCompleted: {
                take()
                const init = { width: Qt.binding(() => slot.width) }
                init[pieces.prop] = Qt.binding(() => slot.value)
                made = pieces.byKey[key].v[pieces.piece].createObject(slot, init)
            }
        }
    }
    component Title: Text {
        color: page.cSub
        font.pixelSize: page.px(12)
        font.weight: Font.DemiBold
        font.letterSpacing: page.px(12) * 0.08
        font.capitalization: Font.AllUppercase
    }

    Rectangle { anchors.fill: parent; color: page.narrow ? appTheme.mantle : appTheme.background }

    Flickable {
        id: flick
        objectName: "queuePage"
        width: page.narrow || !page.drawerOpen ? page.width : page.width - page.view.drawerWidth
        height: page.height
        contentWidth: width
        contentHeight: col.implicitHeight + col.y * 2
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        Column {
            id: col
            x: page.px(page.narrow ? 12 : 40)
            y: page.px(page.narrow ? 12 : 32)
            width: flick.width - 2 * x
            spacing: page.px(page.narrow ? 20 : 36)

            Item {
                width: parent.width
                height: title.height
                Text {
                    id: title
                    text: qsTr("Queue")
                    color: page.cText
                    font.pixelSize: page.px(22)
                    font.weight: Font.DemiBold
                    font.letterSpacing: -0.2
                }
                Text {
                    objectName: "queueTotals"
                    anchors.right: foldAll.visible ? foldAll.left : parent.right
                    anchors.rightMargin: foldAll.visible ? page.px(18) : 0
                    anchors.baseline: title.baseline
                    width: Math.min(implicitWidth, Math.max(0, parent.width - title.width - page.px(14)
                                                               - (foldAll.visible ? foldAll.width + page.px(18) : 0)))
                    elide: Text.ElideRight
                    text: {
                        const parts = [], runs = page.counts.running || 0
                        if (runs) parts.push(qsTr("%1 running").arg(runs))
                        if (page.needsYou) parts.push(page.needsYou === 1 ? qsTr("1 needs you") : qsTr("%1 need you").arg(page.needsYou))
                        return parts.join(" · ")
                    }
                    color: page.cSub
                    font.pixelSize: page.px(13)
                }
                Item {
                    id: foldAll
                    objectName: "queueFoldAll"
                    visible: page.foldable.length > 1
                    anchors.right: parent.right
                    width: foldAllText.implicitWidth
                    height: parent.height
                    function toggle() { folds.set(page.foldable.map(v => v.at), !page.allFolded) }
                    Accessible.role: Accessible.Button
                    Accessible.name: foldAllText.text
                    Accessible.onPressAction: toggle()
                    Text {
                        id: foldAllText
                        objectName: "queueFoldAllText"
                        y: title.baselineOffset - baselineOffset
                        text: page.allFolded ? qsTr("Open all") : qsTr("Fold all")
                        color: foldAllHover.hovered ? page.cText : page.cSub
                        font.pixelSize: page.px(13)
                        font.underline: foldAllHover.hovered
                        Accessible.ignored: true
                    }
                    HoverHandler { id: foldAllHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler {  // as QueueView's Tap
                        gesturePolicy: TapHandler.ReleaseWithinBounds
                        onPressedChanged: page.press(pressed)
                        onTapped: foldAll.toggle()
                    }
                }
            }

            Text {
                objectName: "queueOverviewError"
                visible: text.length > 0
                width: parent.width
                text: overview.error ? qsTr("Can't tell what's open in other repositories: %1").arg(overview.error) : ""
                color: page.cSub
                wrapMode: Text.WordWrap
                font.pixelSize: page.px(12)
            }

            Column {
                objectName: "queueProposalsSection"
                visible: page.plans.length > 0
                width: parent.width
                spacing: page.px(14)
                Title { text: page.plans.length === 1 ? qsTr("Proposed plan") : qsTr("Proposed plans") }
                Pieces { entries: page.plans; piece: "proposalPiece"; prop: "proposal"; pieceWidth: col.width }
            }

            Column {
                objectName: "queueNeedsSection"
                visible: page.cards.length > 0
                width: parent.width
                spacing: page.px(14)
                Item {
                    width: parent.width
                    height: needsTitle.implicitHeight
                    Title { id: needsTitle; text: qsTr("Needs you") }
                    Text {
                        objectName: "queueNeedsCount"
                        x: needsTitle.width + page.px(24)
                        width: Math.max(0, parent.width - x)
                        visible: width > page.px(16)
                        horizontalAlignment: Text.AlignRight
                        elide: Text.ElideRight
                        text: page.home ? page.home.needsCountText(page.counts) : ""
                        color: page.cSub
                        font.pixelSize: page.px(12)
                    }
                }
                Grid {
                    id: grid
                    width: parent.width
                    readonly property real gap: page.px(12)
                    columns: Math.max(1, Math.floor((width + gap) / (page.px(280) + gap)))
                    columnSpacing: gap
                    rowSpacing: gap
                    Pieces {
                        entries: page.cards
                        piece: "cardPiece"
                        prop: "n"
                        pieceWidth: (grid.width - (grid.columns - 1) * grid.gap) / grid.columns
                    }
                }
            }

            Column {
                width: parent.width
                spacing: page.px(page.narrow ? 28 : 36)
                Repeater {
                    id: repeater
                    model: ListModel { id: parts }
                    delegate: QueueView {
                        id: one
                        required property string dir
                        // Its repository's root, once known: kept while it can't be read.
                        property string at: directory
                        property bool wasRead: false
                        objectName: "queueSection:" + at
                        width: parent ? parent.width : 0
                        height: implicitHeight
                        // Opened outside of a repository: that's said only when there's
                        // nothing else.
                        readonly property bool listed: (dir.length > 0 && !model.noRepository) || page.views.length < 2
                        visible: listed
                        part: true
                        panel: page.foldable.length > 1
                        z: dragging ? 1 : 0
                        folded: folds.folded.indexOf(at) >= 0
                        onFoldToggled: folds.set([at], !folded)
                        overlay: above
                        noticeHost: notices
                        directory: dir
                        repoLabel: page.labels[at] || at.split("/").pop()
                        showEmpty: page.nothingOpen
                        hold: page.holding
                        shown: page.shown
                        Connections {
                            target: one.model
                            function onChanged() {
                                if (one.model.root) { one.at = one.model.root; one.wasRead = true }
                                Qt.callLater(page.sync)
                            }
                        }
                        onSelectedChanged: {
                            if (selected) page.only(one)
                            else Qt.callLater(page.sync)
                        }
                        onWorkingChanged: Qt.callLater(page.sync)
                        onNoticeChanged: Qt.callLater(page.sync)
                        onOpenFile: (path) => page.openFile(path)
                        onGoToPane: (id) => page.goToPane(id)
                        onOpenWorkers: (title, paneIds, done) => page.openWorkers(title, paneIds, done)
                        onOpenDiff: (worktree, base) => page.openDiff(worktree, base)
                        onOpenAgent: (directory, argv, title) => page.openAgent(directory, argv, title)
                        onActivated: page.activated()
                    }
                }
            }

            Column {
                visible: !page.narrow && page.views.some(v => !v.folded && (v.tracks.length > 0 || v.loose.length > 0))
                width: parent.width
                Rectangle { width: parent.width; height: 1; color: page.cLine }
                Loader {
                    objectName: "queueLegend"
                    width: parent.width
                    sourceComponent: page.home ? page.home.legendPiece : null
                }
            }

            Column {
                objectName: "queuePastSection"
                visible: page.past.length > 0
                width: parent.width
                spacing: page.px(page.narrow ? 4 : 8)
                QueuePastHead {
                    qv: page
                    count: page.past.length
                    open: page.pastOpen
                    onToggled: page.pastOpen = !page.pastOpen
                }
                Pieces { entries: page.pastOpen ? page.past : []; piece: "pastPiece"; prop: "r"; pieceWidth: col.width }
            }
        }
    }

    // Over the page: each queue's drawer and review box, and what an action said.
    Item {
        id: above
        anchors.fill: parent
        Column {
            id: notices
            x: col.x
            width: col.width
            anchors.bottom: parent.bottom
            anchors.bottomMargin: page.px(12)
            spacing: page.px(8)
        }
    }
}
