import QtQuick
import Cortland

// One tab: its panes, placed by the split tree. Pane views are created once
// and only moved and resized as the tree changes, so splitting or closing a
// neighbor never restarts a shell.
Item {
    id: grid

    property var tree: ({})
    property string activePane: ""
    property string customTitle: ""
    property bool current: false
    // Pane views by id, filled as delegates are created.
    property var views: ({})
    readonly property int gap: 1
    readonly property var rects: paneLayout.rects(tree, width, height, gap)
    readonly property var dividerList: paneLayout.dividers(tree, width, height, gap)
    readonly property var activeView: views[activePane] || null
    readonly property string title: {
        if (customTitle.length > 0) return customTitle
        const v = activeView
        if (!v) return ""
        if (v.title.length > 0) return v.title
        const dir = v.workingDirectory
        return dir.length > 0 ? dir.split("/").filter(s => s.length > 0).pop() || "/" : ""
    }

    signal emptied()
    signal paneFinished(string paneId)

    ListModel { id: panes }

    function addPane(paneId, cwd, command) {
        panes.append({ paneId: paneId, startDirectory: cwd || "", startCommand: command || "" })
    }

    function focusPane(paneId) {
        const v = views[paneId]
        if (!v) return
        activePane = paneId
        v.forceActiveFocus()
    }

    function split(direction, newId) {
        if (!paneLayout.canSplit(tree)) return false
        const from = activeView
        addPane(newId, from ? from.workingDirectory : "", "")
        tree = paneLayout.split(tree, activePane, direction, newId)
        Qt.callLater(focusPane, newId)
        return true
    }

    function removePane(paneId) {
        for (let i = 0; i < panes.count; ++i) {
            if (panes.get(i).paneId === paneId) {
                panes.remove(i)
                break
            }
        }
        const next = paneLayout.remove(tree, paneId)
        const ids = paneLayout.panes(tree)
        const fallback = paneLayout.cycle(tree, paneId, -1)
        delete views[paneId]
        tree = next
        if (paneLayout.count(next) === 0) {
            emptied()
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

    function runningProcesses() {
        const out = []
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            if (v && v.hasRunningProcess()) out.push(v.foregroundProcess())
        }
        return out
    }

    function sessionState() {
        const paneStates = {}
        for (const id of paneLayout.panes(tree)) {
            const v = views[id]
            paneStates[id] = { cwd: v ? v.workingDirectory : "" }
        }
        return { tree: tree, activePane: activePane, title: customTitle, panes: paneStates }
    }

    onCurrentChanged: if (current) Qt.callLater(focusPane, activePane)

    Repeater {
        model: panes
        delegate: TerminalView {
            id: view
            required property string paneId
            // Not "command" or "workingDirectory": those would shadow the
            // view's own properties.
            required property string startDirectory
            required property string startCommand
            readonly property var rect: grid.rects[paneId] || ({ x: 0, y: 0, width: 0, height: 0 })

            x: rect.x
            y: rect.y
            width: rect.width
            height: rect.height
            visible: width > 0 && height > 0
            dimmed: paneLayout.count(grid.tree) > 1 && grid.activePane !== paneId

            theme: appTheme
            workingDirectory: startDirectory
            command: startCommand
            environment: ["CORTLAND_PANE_ID=" + paneId]
            fontFamily: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
            fontSize: config.fontSize
            padding: config.padding
            cursorShape: config.cursorShape
            cursorBlink: config.cursorBlink
            backgroundOpacity: config.opacity
            scrollbackLines: config.scrollbackLines
            clipboardWrite: config.clipboardWrite
            allowHyperlinks: config.allowHyperlinks
            shellProgram: config.shellProgram
            shellArgs: config.shellArgs

            Component.onCompleted: {
                grid.views[paneId] = view
                if (grid.activePane.length === 0) grid.activePane = paneId
                if (grid.current && grid.activePane === paneId) Qt.callLater(grid.focusPane, paneId)
            }
            onActiveFocusChanged: if (activeFocus) grid.activePane = paneId
            onFinished: grid.paneFinished(paneId)
            onLinkActivated: (url) => Qt.openUrlExternally(url)

            // A thin scrollbar that appears only while scrolled back.
            Rectangle {
                visible: view.scrolledBack
                anchors.right: parent.right
                anchors.rightMargin: 3
                width: 4
                radius: 2
                color: appTheme.foreground
                opacity: 0.35
                y: view.scrollPosition * view.height
                height: Math.max(24, view.scrollSize * view.height)
            }
        }
    }

    // Dividers between panes: a hairline, with a wider grab area for dragging.
    Repeater {
        model: grid.dividerList
        delegate: Item {
            required property var modelData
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
                    if (!pressed) return
                    const p = mapToItem(grid, mouse.x, mouse.y)
                    const along = modelData.vertical ? p.x : p.y
                    const fraction = (along - modelData.parentStart) / modelData.parentExtent
                    grid.tree = paneLayout.resize(grid.tree, modelData.path, modelData.index, fraction)
                }
            }
        }
    }
}
