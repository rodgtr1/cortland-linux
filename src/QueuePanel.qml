import QtQuick
import Cortland

// The queue panel (docs/queue.md, "This repo and All"), in the sidebar and as
// a pane: the focused pane's queue (QueueView), or with All on, every
// repository with open work (QueueAll).
//
// In All, each repository opened from the list has a QueueView of its own,
// whose directory never changes. So whatever is done in its drawer, its review
// box or its whole queue, and whatever follows from an answer that comes
// later, goes to that repository; nothing here follows the focused pane.
FocusScope {
    id: panel

    // The focused pane and its folder: This repo's.
    property string directory: ""
    property string paneId: ""
    property bool shown: true
    // Keeps `attention` (the rail's badge) live while not shown.
    property bool counting: false
    // False in a remote window: the queues here are this machine's.
    property bool hasScope: true

    readonly property bool narrow: width < 620
    readonly property bool all: hasScope && config.queueAllRepos === true
    // In All: the repository whose whole queue shows in the list's place, and
    // the one whose drawer was opened over the list.
    property string repo: ""
    property string over: ""
    property var repoView: null
    // The QueueView in use: what's open is in it.
    readonly property var view: all && repoView ? repoView : here
    readonly property alias here: here
    readonly property alias list: list
    readonly property alias overview: overview
    readonly property bool nothingOpen: all && overview.loaded && overview.repos.length === 0
    readonly property int attention: all ? overview.needsYou : here.model.attention
    readonly property string repoLabel: {
        if (!all) return here.model.repoName
        for (const r of overview.repos) if (r.root === repo) return r.label
        return repo.split("/").pop()
    }
    // "2 need you", for the title row; "" when nothing does.
    readonly property string needsText: !all || overview.needsYou === 0 ? ""
        : overview.needsYou === 1 ? qsTr("1 needs you") : qsTr("%1 need you").arg(overview.needsYou)

    signal openFile(string path)
    signal goToPane(string paneId)
    signal openWorkers(string title, var paneIds, var done)
    signal openDiff(string worktree, string base)
    signal openAgent(string directory, var argv, string title)
    signal activated()

    // The switch: remembered in the config, so every window and restart has it.
    // Either side also leaves the repository opened from the list.
    function setAll(on) {
        leaveRepo()
        if (on) here.closeDrawer()
        if (on !== all) config.setBool("queue", "all_repos", on)
    }
    onAllChanged: leaveRepo()
    function leaveRepo() {
        if (repoView) repoView.closeDrawer()
        repo = ""
        over = ""
        repoView = null
        dropClosed()
    }
    // The repository's whole queue, in the list's place; "" for the list.
    function showRepo(root) {
        if (!all || root === repo) return
        if (!root) { leaveRepo(); return }
        use(root)
        repo = root
        over = ""
    }
    // An item in its own repository's queue: over the list, or in that queue
    // when it's the one showing. In This repo, the queue shown has it.
    function openItem(root, id, how) {
        if (!all) { here.select(id); return }
        use(root)
        if (repo !== root) {
            repo = ""
            over = root
        }
        repoView.openFor(id, how || "")
    }
    // A PR's next step, in its own repository's queue, over the list.
    function runPr(root, unit, next) {
        if (next.action === "view_pr") { Qt.openUrlExternally(next.view_url); return }
        use(root)
        over = root
        repoView.runFor(unit, next)
    }
    // Its QueueView once something of it was opened: what a button there is at.
    function openedView(root) {
        for (let i = 0; i < views.count; ++i) {
            const v = views.itemAt(i)
            if (v && v.root === root) return v
        }
        return null
    }
    function use(root) {
        const v = viewOf(root)
        if (repoView && repoView !== v) repoView.closeDrawer()
        repoView = v
    }
    function viewOf(root) {
        for (let i = 0; i < opened.count; ++i) if (opened.get(i).root === root) return views.itemAt(i)
        opened.append({ root: root })
        return views.itemAt(opened.count - 1)
    }
    // Those the list no longer has, unless one is shown or still at work.
    function dropClosed() {
        for (let i = opened.count - 1; i >= 0; --i) {
            const root = opened.get(i).root, v = views.itemAt(i)
            if (v !== repoView && !(v && v.working) && !overview.repos.some(r => r.root === root)) opened.remove(i)
        }
    }
    // A new spec for the repository on screen, else the focused pane's.
    function addItem() {
        if (all && repo) repoView.addItem()
        else here.addItem(here.model.active ? "" : directory)
    }

    Keys.onEscapePressed: (event) => {
        if (view.drawerOpen || view.reviewOpen) view.closeDrawer()
        else event.accepted = false
    }

    QueueOverview {
        id: overview
        active: panel.all && config.queueEnabled && ((panel.shown && panel.visible) || panel.counting)
        held: !!here.model.held  // the list's rows say they're pressed there
        onReposChanged: panel.dropClosed()
    }

    // This repo's. In All it's off, but for the ways to add work when nothing
    // is open anywhere, which are for the focused pane's repository.
    QueueView {
        id: here
        anchors.fill: parent
        visible: !panel.all || panel.nothingOpen
        bare: panel.all
        z: panel.all ? 1 : 0
        host: panel
        directory: panel.directory
        paneId: panel.paneId
        shown: panel.shown
        counting: panel.counting && !panel.all
        onOpenFile: (path) => panel.openFile(path)
        onGoToPane: (id) => panel.goToPane(id)
        onOpenWorkers: (title, paneIds, done) => panel.openWorkers(title, paneIds, done)
        onOpenDiff: (worktree, base) => panel.openDiff(worktree, base)
        onOpenAgent: (directory, argv, title) => panel.openAgent(directory, argv, title)
        onActivated: panel.activated()
    }

    QueueAll {
        id: list
        visible: panel.all && !panel.repo
        host: panel
        qv: here
        width: panel.narrow || !panel.over || !panel.view.drawerOpen ? panel.width : panel.width - panel.view.drawerWidth
        height: panel.height
    }

    ListModel { id: opened }
    Repeater {
        id: views
        model: opened
        delegate: QueueView {
            id: one
            required property string root
            anchors.fill: parent
            visible: panel.all && panel.repoView === one
            bare: panel.repo !== root
            z: 2
            host: panel
            directory: root
            shown: panel.shown
            onOpenFile: (path) => panel.openFile(path)
            onGoToPane: (id) => panel.goToPane(id)
            onOpenWorkers: (title, paneIds, done) => panel.openWorkers(title, paneIds, done)
            onOpenDiff: (worktree, base) => panel.openDiff(worktree, base)
            onOpenAgent: (directory, argv, title) => panel.openAgent(directory, argv, title)
            onActivated: panel.activated()
        }
    }
}
