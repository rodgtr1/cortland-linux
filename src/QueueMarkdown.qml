import QtQuick
import Cortland

// Markdown in the queue's look: a spec, a worker's report or question,
// rendered (headings, lists, code on a tint, bold and italic, links) in the
// theme's colors and the panel's text size, and selectable. Rendering is the
// editor's read mode's (MarkdownText over editor/markdownreader), sized for a
// panel.
//
// Links: http(s) and mailto open in the browser (openUrl); a path to a file
// that exists, relative to `directories` in turn (or absolute), opens in the
// editor (openFile); anything else is `unresolved`.
Item {
    id: md
    property var qv                    // the QueueView: px, mono, colors
    property string text: ""
    // Where relative links resolve, tried in order (the repository, then the
    // spec's own folder).
    property var directories: []
    property color color: appTheme.subtext0
    property int pixelSize: qv ? qv.px(13) : 13
    readonly property alias edit: body

    signal openFile(string path)
    signal openUrl(string url)
    signal unresolved(string link)

    implicitHeight: body.implicitHeight
    width: parent ? parent.width : 0
    height: implicitHeight

    // Where a link goes: { kind: "url" | "file" | "none", target }.
    function route(link) {
        if (/^(https?|mailto):/i.test(link)) return { kind: "url", target: link }
        const dirs = (md.directories || []).filter(d => !!d)
        for (const d of dirs.length > 0 ? dirs : [""]) {
            const path = renderer.localTarget(link, d)
            if (path.length > 0) return { kind: "file", target: path }
        }
        return { kind: "none", target: link }
    }
    function follow(link) {
        const r = route(link)
        if (r.kind === "url") md.openUrl(r.target)
        else if (r.kind === "file") md.openFile(r.target)
        else md.unresolved(link)
    }
    // What a reader sees, without the markup.
    function plainText() { return renderer.plainText() }

    MarkdownText {
        id: renderer
        document: body.textDocument
        markdown: md.text
        baseDirectory: (md.directories || []).find(d => !!d) || ""
        fontFamily: Qt.application.font.family
        codeFamily: md.qv ? md.qv.mono : "monospace"
        pixelSize: md.pixelSize
        headingColor: appTheme.foreground
        secondaryColor: appTheme.subtext0
        mutedColor: appTheme.overlay0
        linkColor: appTheme.accent
        codeBackground: appTheme.surface0
    }

    // Code blocks: a tint under the text, a little wider than it.
    Repeater {
        model: renderer.fills
        delegate: Rectangle {
            required property var modelData
            x: -6
            y: body.y + modelData.y - 4
            width: body.width + 12
            height: modelData.height + 8
            radius: 6
            color: appTheme.surface0
        }
    }

    TextEdit {
        id: body
        width: parent.width
        readOnly: true
        selectByMouse: true
        textFormat: TextEdit.RichText
        wrapMode: TextEdit.Wrap
        color: md.color
        selectionColor: appTheme.accent
        selectedTextColor: appTheme.accentForeground
        font.pixelSize: md.pixelSize
        onLinkActivated: (link) => md.follow(link)
        onWidthChanged: fillTimer.restart()
        onContentHeightChanged: fillTimer.restart()
        Timer { id: fillTimer; interval: 30; onTriggered: renderer.updateFills() }
        HoverHandler { cursorShape: body.hoveredLink.length > 0 ? Qt.PointingHandCursor : Qt.IBeamCursor }
    }
}
