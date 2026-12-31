import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// Keyboard Shortcuts (Ctrl+Shift+K, and the palette), as on the Mac: every
// binding by category, with the changes pane's single keys, and a field
// that narrows the list. Esc closes it.
Popup {
    id: overlay
    parent: Overlay.overlay
    x: Math.round((parent.width - width) / 2)
    y: Math.round((parent.height - height) / 2)
    width: Math.min(760, parent.width - 80)
    height: Math.min(640, parent.height - 80)
    modal: true
    focus: true
    padding: 0
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.5) }
    Material.roundedScale: appTheme.radius
    background: Rectangle {
        color: appTheme.mantle
        radius: Math.min(10, appTheme.radius)
        border.color: appTheme.surface0
    }

    // [category, [[keys, what], ...]]. Kept beside Main.qml's Shortcut
    // items and the terminal's own keys (terminalview.cpp keyPressEvent).
    readonly property var groups: [
        [qsTr("Tabs"), [
            ["Ctrl+Shift+T", qsTr("New tab")],
            ["Ctrl+Shift+Alt+T", qsTr("New sandboxed tab (Linux)")],
            ["Ctrl+Shift+W", qsTr("Close the current tab")],
            ["Ctrl+Tab  ·  Ctrl+PgDown", qsTr("Next tab")],
            ["Ctrl+Shift+Tab  ·  Ctrl+PgUp", qsTr("Previous tab")],
            ["Alt+1 – Alt+9", qsTr("Switch to tab by number (Alt+9 is the last)")]]],
        [qsTr("Panes"), [
            ["Ctrl+Shift+D", qsTr("Split right")],
            ["Ctrl+Shift+Alt+D", qsTr("Split down")],
            ["Ctrl+Shift+Alt+S", qsTr("New sandboxed pane (split right, Linux)")],
            ["Ctrl+Shift+Alt+W", qsTr("Close the current pane")],
            ["Ctrl+Shift+]  ·  Ctrl+Shift+[", qsTr("Focus next / previous pane")],
            ["Ctrl+Alt+Arrows", qsTr("Focus the pane in that direction")]]],
        [qsTr("Sidebar"), [
            ["Ctrl+Shift+B", qsTr("Toggle the sidebar")],
            ["Ctrl+Shift+E", qsTr("Files panel")],
            ["Ctrl+Shift+G", qsTr("Changes panel")],
            ["Ctrl+Shift+Alt+F", qsTr("Search in files")],
            ["Ctrl+Shift+A", qsTr("Agents panel")]]
            // The queue's only while it's on ([queue] enabled).
            .concat(config.queueEnabled ? [["Ctrl+Shift+Q", qsTr("Queue panel")]] : [])
            .concat([["Ctrl+Shift+.", qsTr("Show or hide hidden files in the Files panel")]])],
        [qsTr("Agents"), [
            ["Ctrl+Shift+J", qsTr("Jump to the next agent needing you")],
            ["Enter  ·  Ctrl+Enter", qsTr("In the inbox: show the agent, or keep a headless one in a tab")],
            ["Ctrl+Shift+Enter", qsTr("Approve the oldest edit waiting for review")],
            ["Ctrl+Shift+Backspace", qsTr("Reject the oldest edit waiting for review")],
            ["Ctrl+Shift+S", qsTr("Session Recall: find and resume past sessions")]]],
        [qsTr("Files"), [
            ["Ctrl+Shift+O", qsTr("Quick open: search file names")],
            ["Ctrl+Shift+P", qsTr("Command palette, including tagged agent skills")],
            ["Ctrl+click", qsTr("Open the file path or link under the pointer")]]],
        [qsTr("Terminal"), [
            ["Ctrl+Shift+F", qsTr("Find in the pane's scrollback")],
            ["Ctrl+Shift+Up  ·  Ctrl+Shift+Down", qsTr("Jump to the previous / next prompt")],
            ["Ctrl+Shift+C", qsTr("Copy the selection")],
            ["Ctrl+Shift+V  ·  Shift+Insert", qsTr("Paste (an image becomes a file path, or goes to the running agent)")],
            ["Middle-click", qsTr("Paste the last selection")],
            ["Shift+drag", qsTr("Select text even in full-screen programs")],
            ["Shift+PgUp  ·  Shift+PgDown", qsTr("Scroll a page")],
            ["Ctrl+=  ·  Ctrl+-  ·  Ctrl+0", qsTr("Zoom in / out / reset")]]],
        [qsTr("Editor"), [
            ["Ctrl+S", qsTr("Save the file")],
            ["Ctrl+Shift+Alt+I", qsTr("Format the document with the project's formatter (Prettier, rustfmt, gofmt, ...)")],
            ["Ctrl+Shift+M", qsTr("Markdown: switch between reader and editor")],
            ["Ctrl+Shift+L", qsTr("Send the selected lines to the agent working in the file's repository")],
            ["Ctrl+Shift+F", qsTr("Find in the file")],
            ["Ctrl+H", qsTr("Find and replace in the file")],
            ["Ctrl+/", qsTr("Comment or uncomment the selected lines")],
            ["Ctrl+]  ·  Ctrl+[", qsTr("Indent / outdent the selected lines")],
            ["Tab  ·  Shift+Tab", qsTr("Indent, or outdent the selected lines")]]],
        [qsTr("Changes panel"), [
            ["Up  ·  Down", qsTr("Select a changed file")],
            ["Enter", qsTr("Show the selected file's changes")],
            ["Space", qsTr("Stage or unstage the selected file")],
            ["Ctrl+Enter", qsTr("Commit the staged changes")]]],
        [qsTr("Session Recall"), [
            ["Enter  ·  Ctrl+Enter", qsTr("Resume the selected session / show its transcript")],
            ["Ctrl+1 … Ctrl+5", qsTr("Show all sessions / Claude / Codex / Antigravity / Pi")]]],
        [qsTr("Changes pane"), [
            ["j  ·  k", qsTr("Next / previous change")],
            ["Shift+J  ·  Shift+K", qsTr("Next / previous file")],
            ["v", qsTr("Mark the current file viewed")],
            ["x", qsTr("Collapse or expand the current file")],
            ["s", qsTr("Stage the current file (unstage if fully staged)")],
            ["o", qsTr("Open the current file in the editor")],
            ["c", qsTr("Comment on the current change")],
            ["Ctrl+Enter", qsTr("Send review comments to the agent")]]],
        [qsTr("General"), [
            ["Ctrl+,", qsTr("Preferences")],
            ["Ctrl+Shift+K", qsTr("This list")],
            ["Esc", qsTr("Close a panel or dialog")]]]
    ]

    // The groups with only rows matching the filter, by keys or words.
    readonly property var shown: {
        const q = filter.text.trim().toLowerCase()
        const out = []
        for (const g of groups) {
            const rows = q.length === 0 ? g[1]
                : g[1].filter(r => r[0].toLowerCase().indexOf(q) >= 0 || r[1].toLowerCase().indexOf(q) >= 0
                                   || g[0].toLowerCase().indexOf(q) >= 0)
            if (rows.length > 0) out.push([g[0], rows])
        }
        return out
    }

    onOpened: { filter.text = ""; filter.forceActiveFocus(); scroller.contentItem.contentY = 0 }

    Text {
        id: heading
        x: 24
        y: 20
        text: qsTr("Keyboard Shortcuts")
        color: appTheme.foreground
        font.pixelSize: 18
        font.weight: Font.DemiBold
    }
    TextField {
        id: filter
        anchors.right: parent.right
        anchors.rightMargin: 20
        anchors.verticalCenter: heading.verticalCenter
        width: 240
        height: 32
        leftPadding: 10
        topPadding: 0
        bottomPadding: 0
        verticalAlignment: TextInput.AlignVCenter
        font.pixelSize: 13
        color: appTheme.foreground
        background: Rectangle {
            radius: Math.min(6, appTheme.radius)
            color: appTheme.background
            border.color: filter.activeFocus ? appTheme.accent : appTheme.surface0
            Text {
                x: filter.leftPadding
                anchors.verticalCenter: parent.verticalCenter
                visible: filter.text.length === 0
                text: qsTr("Filter…")
                color: appTheme.overlay0
                font.pixelSize: 13
            }
        }
        Keys.onEscapePressed: overlay.close()
    }

    ScrollView {
        id: scroller
        anchors.top: heading.bottom
        anchors.topMargin: 16
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 12
        contentWidth: availableWidth
        clip: true

        Column {
            x: 24
            width: scroller.availableWidth - 48
            spacing: 18
            Repeater {
                model: overlay.shown
                delegate: Column {
                    id: group
                    required property var modelData
                    width: parent.width
                    spacing: 4
                    Text {
                        text: group.modelData[0].toLocaleUpperCase(Qt.locale())
                        color: appTheme.overlay0
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                        font.letterSpacing: 0.6
                        bottomPadding: 2
                    }
                    Repeater {
                        model: group.modelData[1]
                        delegate: Item {
                            id: line
                            required property var modelData
                            width: group.width
                            height: Math.max(keysRow.height, what.implicitHeight) + 6
                            // Each key combination as a chip; "·" separates alternatives.
                            Flow {
                                id: keysRow
                                width: 250
                                spacing: 4
                                Repeater {
                                    model: line.modelData[0].split("  ·  ")
                                    delegate: Rectangle {
                                        required property string modelData
                                        width: keyText.implicitWidth + 12
                                        height: 22
                                        radius: 4
                                        color: appTheme.surface0
                                        Text {
                                            id: keyText
                                            anchors.centerIn: parent
                                            text: parent.modelData
                                            color: appTheme.foreground
                                            font.family: config.fontFamily.length > 0 ? config.fontFamily : "monospace"
                                            font.pixelSize: 12
                                        }
                                    }
                                }
                            }
                            Text {
                                id: what
                                anchors.left: keysRow.right
                                anchors.leftMargin: 16
                                anchors.right: parent.right
                                y: 3
                                text: line.modelData[1]
                                color: appTheme.subtext0
                                font.pixelSize: 13
                                wrapMode: Text.WordWrap
                            }
                        }
                    }
                }
            }
            Text {
                visible: overlay.shown.length === 0
                text: qsTr("No shortcuts match.")
                color: appTheme.overlay0
                font.pixelSize: 13
            }
        }
    }
}
