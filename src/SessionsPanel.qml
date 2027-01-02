import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Session Recall: every past Claude Code, Codex, agy, Pi, and Grok session on this machine,
// most recently used first, with the selected one's last few exchanges beside
// the list when the window has room. Type to filter, Enter resumes the selected
// one in a new tab, Ctrl+Enter shows its whole transcript, Esc closes. Deep
// searches inside the transcripts too.
Popup {
    id: panel
    // Where a session that never recorded its directory resumes.
    property string fallbackCwd: ""

    modal: true
    focus: true
    anchors.centerIn: Overlay.overlay
    // Room for the list and the preview side by side.
    readonly property bool wide: parent !== null && parent.width - 80 >= 860
    // A narrow window gives up some of the margin, so the agents and Deep fit
    // on their line in a wide font too.
    width: Math.min(wide ? 1160 : 720, Math.max((parent ? parent.width : 720) - 80, Math.min(400, (parent ? parent.width : 720) - 40)))
    height: Math.min(wide ? 640 : 520, (parent ? parent.height : 520) - 80)
    padding: 0
    Material.roundedScale: appTheme.radius
    Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.45) }
    background: Rectangle {
        color: appTheme.surface
        radius: appTheme.radius
        border.color: Qt.rgba(appTheme.foreground.r, appTheme.foreground.g, appTheme.foreground.b, 0.12)
    }

    onOpened: {
        recall.reload()
        list.currentIndex = 0
        list.positionViewAtBeginning()
        field.forceActiveFocus()
        field.selectAll()
        selectCurrent()
    }
    onWideChanged: selectCurrent()

    // Has the preview beside the list follow the selection.
    function selectCurrent() {
        if (opened && wide && !refreshing) recall.select(list.count > 0 ? list.currentIndex : -1)
    }
    // New rows come while someone moves through the old ones: the scan's, a
    // deep search's, a changed title. A ListView given another model starts at
    // its top, so the session they moved to is found again, and the same
    // search stays scrolled where it was. The top row stays the top one,
    // whichever session that is.
    property bool refreshing: false
    property string shownSearch
    function showRows() {
        const path = list.currentIndex > 0 ? list.model[list.currentIndex].path : ""
        const offset = list.contentY - list.originY
        const search = JSON.stringify([recall.query, recall.agentFilter, recall.deep])
        refreshing = true
        list.model = recall.rows
        const at = path.length > 0 ? recall.rows.findIndex(r => r.path === path) : -1
        if (at > 0) list.currentIndex = at
        if (at > 0 || search === shownSearch) {
            list.forceLayout()
            list.contentY = list.originY + Math.max(0, Math.min(offset, list.contentHeight - list.height))
        }
        if (at > 0) list.positionViewAtIndex(at, ListView.Contain)
        shownSearch = search
        refreshing = false
        selectCurrent()
    }
    Connections {
        target: recall
        function onRowsChanged() { panel.showRows() }
    }
    Component.onCompleted: showRows()

    function resumeCurrent() {
        if (list.currentIndex < 0 || list.count === 0) return
        recall.resume(list.currentIndex, fallbackCwd)
        close()
    }

    function previewCurrent() {
        if (list.currentIndex < 0 || list.count === 0) return
        recall.preview(list.currentIndex)
        preview.open()
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 12
        spacing: 8

        // In a narrow window the agents and Deep go under the search field.
        GridLayout {
            readonly property bool narrow: panel.width < 640
            Layout.fillWidth: true
            columns: narrow ? 2 : 3
            columnSpacing: 8
            rowSpacing: 4

            TextField {
                id: field
                Layout.fillWidth: true
                Layout.columnSpan: parent.narrow ? 2 : 1
                placeholderText: qsTr("Search past sessions…    Ctrl+Enter: transcript")
                text: recall.query
                onTextEdited: { recall.query = text; list.currentIndex = 0 }
                Keys.onPressed: (event) => {
                    if (event.key === Qt.Key_Down) {
                        list.incrementCurrentIndex()
                        event.accepted = true
                    } else if (event.key === Qt.Key_Up) {
                        list.decrementCurrentIndex()
                        event.accepted = true
                    } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                        if (event.modifiers & Qt.ControlModifier) panel.previewCurrent()
                        else panel.resumeCurrent()
                        event.accepted = true
                    } else if (event.key === Qt.Key_Escape) {
                        panel.close()
                        event.accepted = true
                    } else if ((event.modifiers & Qt.ControlModifier) && event.key >= Qt.Key_1 && event.key <= Qt.Key_6) {
                        // As ⌘1-5 on the Mac, and 6.
                        recall.agentFilter = ["", "claude", "codex", "agy", "pi", "grok"][event.key - Qt.Key_1]
                        list.currentIndex = 0
                        event.accepted = true
                    }
                }
            }

            // All | Claude | Codex | Antigravity | Pi | Grok
            Row {
                objectName: "agentFilter"
                Layout.fillWidth: parent.narrow
                spacing: 2
                Repeater {
                    model: [{ key: "", label: qsTr("All") }, { key: "claude", label: "Claude" }, { key: "codex", label: "Codex" }, { key: "agy", label: "Antigravity" }, { key: "pi", label: "Pi" }, { key: "grok", label: "Grok" }]
                    delegate: Rectangle {
                        required property var modelData
                        readonly property bool on: recall.agentFilter === modelData.key
                        // Closer together, and agy by its short name, where all six and Deep barely fit.
                        width: filterLabel.implicitWidth + (panel.width < 400 ? 8 : 16)
                        height: 26
                        radius: Math.min(4, appTheme.radius)
                        color: on ? Qt.alpha(Qt.color(appTheme.accent), 0.22) : "transparent"
                        Label {
                            id: filterLabel
                            anchors.centerIn: parent
                            text: panel.width < 400 && modelData.key === "agy" ? "Agy" : modelData.label
                            color: parent.on ? appTheme.accent : appTheme.foreground
                            opacity: parent.on ? 1 : 0.7
                            font.pixelSize: 12
                        }
                        TapHandler { onTapped: { recall.agentFilter = modelData.key; field.forceActiveFocus() } }
                    }
                }
            }

            CheckBox {
                objectName: "deepCheck"
                text: qsTr("Deep")
                font.pixelSize: 12
                checked: recall.deep
                onToggled: { recall.deep = checked; field.forceActiveFocus() }
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Also search inside transcripts: prompts, replies, and commands the agent ran")
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 12

            ListView {
                id: list
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                objectName: "sessionList"
                model: []  // showRows
                currentIndex: 0
                onCurrentIndexChanged: panel.selectCurrent()
                highlightMoveDuration: 0
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar {}

                delegate: Rectangle {
                    id: row
                    required property var modelData
                    required property int index
                    width: ListView.view.width
                    height: modelData.lastMessage.length > 0 ? 66 : 48
                    radius: Math.min(4, appTheme.radius)
                    color: ListView.isCurrentItem ? Qt.alpha(Qt.color(appTheme.accent), 0.18)
                                                  : rowHover.hovered ? Qt.rgba(appTheme.foreground.r, appTheme.foreground.g, appTheme.foreground.b, 0.05)
                                                                     : "transparent"
                    Column {
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: 10
                        anchors.rightMargin: 10
                        spacing: 2
                        Label {
                            width: parent.width
                            text: row.modelData.title
                            textFormat: Text.PlainText
                            color: appTheme.foreground
                            font.pixelSize: 13
                            elide: Text.ElideRight
                        }
                        // The last thing the person asked.
                        Label {
                            id: lastMessage
                            width: parent.width
                            visible: row.modelData.lastMessage.length > 0
                            text: "\u203a " + row.modelData.lastMessage
                            textFormat: Text.PlainText
                            color: appTheme.foreground
                            opacity: 0.8
                            font.pixelSize: 12
                            elide: Text.ElideRight
                        }
                        Label {
                            width: parent.width
                            text: row.modelData.subtitle
                            textFormat: Text.PlainText
                            color: appTheme.foreground
                            opacity: 0.55
                            font.pixelSize: 11
                            elide: Text.ElideRight
                        }
                    }
                    HoverHandler { id: rowHover }
                    TapHandler {
                        onTapped: list.currentIndex = row.index
                        onDoubleTapped: { list.currentIndex = row.index; panel.resumeCurrent() }
                    }
                }

                Label {
                    anchors.centerIn: parent
                    visible: list.count === 0
                    text: recall.loading ? qsTr("Reading sessions…")
                                         : recall.query.length > 0 ? "" : qsTr("No Claude Code, Codex, agy, Pi, or Grok sessions on this machine yet.")
                    color: appTheme.foreground
                    opacity: 0.55
                }
            }

            // The selected session's last few exchanges, the newest at the bottom.
            // Only ever shown: the keyboard stays with the search field.
            Rectangle {
                visible: panel.wide
                Layout.fillHeight: true
                Layout.preferredWidth: Math.round(panel.width * 0.44)
                color: appTheme.background
                radius: Math.min(4, appTheme.radius)

                Flickable {
                    id: tail
                    anchors.fill: parent
                    anchors.margins: 12
                    clip: true
                    contentWidth: width
                    contentHeight: exchanges.height
                    boundsBehavior: Flickable.StopAtBounds
                    ScrollBar.vertical: ScrollBar {}
                    function toEnd() { contentY = Math.max(0, contentHeight - height) }
                    onContentHeightChanged: toEnd()
                    onHeightChanged: toEnd()

                    Column {
                        id: exchanges
                        width: tail.width - 12
                        spacing: 12
                        Repeater {
                            model: recall.tailTurns
                            delegate: Column {
                                id: turn
                                required property var modelData
                                width: exchanges.width
                                spacing: 3
                                Label {
                                    width: parent.width
                                    text: turn.modelData.age.length > 0 ? turn.modelData.label + " \u00b7 " + turn.modelData.age
                                                                        : turn.modelData.label
                                    textFormat: Text.PlainText
                                    color: turn.modelData.user ? appTheme.accent : appTheme.foreground
                                    opacity: 0.85
                                    font.pixelSize: 11
                                    font.bold: true
                                    elide: Text.ElideRight
                                }
                                Label {
                                    width: parent.width
                                    text: turn.modelData.text
                                    textFormat: Text.PlainText
                                    wrapMode: Text.Wrap
                                    color: appTheme.foreground
                                    font.pixelSize: 12
                                }
                            }
                        }
                    }
                }

                Label {
                    anchors.centerIn: parent
                    visible: list.count > 0 && recall.tailTurns.length === 0
                    text: recall.tailLoading ? qsTr("Loading…") : qsTr("Nothing in this session to show.")
                    color: appTheme.foreground
                    opacity: 0.55
                }
            }
        }

        Label {
            Layout.fillWidth: true
            visible: text.length > 0
            text: recall.footer
            color: appTheme.foreground
            opacity: 0.55
            font.pixelSize: 11
            horizontalAlignment: Text.AlignRight
        }
    }

    // The read-only transcript. Esc goes back to the list.
    Popup {
        id: preview
        modal: true
        focus: true
        anchors.centerIn: Overlay.overlay
        width: Math.min(820, (panel.parent ? panel.parent.width : 820) - 60)
        height: Math.min(640, (panel.parent ? panel.parent.height : 640) - 60)
        padding: 0
        background: Rectangle {
            color: appTheme.background
            radius: appTheme.radius
            border.color: Qt.rgba(appTheme.foreground.r, appTheme.foreground.g, appTheme.foreground.b, 0.15)
        }
        Material.roundedScale: appTheme.radius
        // The list's dimming is already behind it.
        Overlay.modal: Rectangle { color: "transparent" }
        onClosed: field.forceActiveFocus()

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 16
            spacing: 10

            RowLayout {
                Layout.fillWidth: true
                Label {
                    Layout.fillWidth: true
                    text: recall.previewTitle
                    textFormat: Text.PlainText
                    color: appTheme.foreground
                    font.pixelSize: 15
                    font.bold: true
                    elide: Text.ElideRight
                }
                Button {
                    text: qsTr("Resume")
                    highlighted: true
                    Material.roundedScale: appTheme.radius
                    onClicked: { preview.close(); panel.resumeCurrent() }
                }
            }

            ListView {
                id: turns
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                spacing: 14
                model: recall.previewTurns
                focus: true
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar {}
                Keys.onEscapePressed: preview.close()
                Keys.onReturnPressed: { preview.close(); panel.resumeCurrent() }

                delegate: Column {
                    required property var modelData
                    width: ListView.view.width - 12
                    spacing: 3
                    Label {
                        text: modelData.label
                        color: modelData.user ? appTheme.accent : appTheme.foreground
                        opacity: modelData.tool ? 0.55 : 0.85
                        font.pixelSize: 11
                        font.bold: true
                    }
                    TextEdit {
                        width: parent.width
                        text: modelData.text
                        readOnly: true
                        selectByMouse: true
                        wrapMode: Text.Wrap
                        color: appTheme.foreground
                        opacity: modelData.tool ? 0.7 : 1
                        font.family: modelData.tool ? "monospace" : Qt.application.font.family
                        font.pixelSize: modelData.tool ? 12 : 13
                    }
                }

                Label {
                    anchors.centerIn: parent
                    visible: turns.count === 0
                    text: recall.previewLoading ? qsTr("Loading transcript…") : qsTr("Nothing in this session to show.")
                    color: appTheme.foreground
                    opacity: 0.55
                }
            }
        }
    }
}
