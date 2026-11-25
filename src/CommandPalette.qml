import QtQuick

// The command palette (Ctrl+Shift+P), as on the Mac: every window command
// with its shortcut, fuzzy-filtered, and the agent skills tagged
// `cortland-palette: true`, which type their slash command into the
// focused pane. The commands come from Main.qml beside the functions they
// call: [{ title, shortcut, icon, run }].
FilterList {
    id: palette
    property var commands: []
    property var entries: []

    placeholder: qsTr("Type a command…")
    titleRole: "title"
    subtitleRole: "subtitle"
    iconRole: "icon"
    emptyText: qsTr("No matching commands")
    model: ListModel { id: shown }

    function show(commands) {
        entries = commands
        query = ""
        refilter()
        open()
    }
    function refilter() {
        const q = query.trim()
        let rows = []
        for (let i = 0; i < entries.length; ++i) {
            const s = q.length === 0 ? 0 : paletteHelper.score(entries[i].title, q)
            if (s >= 0) rows.push({ index: i, score: s })
        }
        // Highest score first; ties keep the list's own order.
        if (q.length > 0) rows.sort((a, b) => b.score - a.score || a.index - b.index)
        shown.clear()
        for (const r of rows) {
            const e = entries[r.index]
            shown.append({ title: e.title, subtitle: e.shortcut || "", icon: e.icon || "", key: r.index })
        }
    }
    onQueryChanged: refilter()
    onActivated: (i) => {
        const e = entries[shown.get(i).key]
        // After the palette has closed, so a command that opens a dialog or
        // moves focus isn't undone by the palette handing focus back.
        Qt.callLater(e.run)
    }
}
