import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQml.Models
import Cortland

// A changes pane, as on the Mac: a bar with the Uncommitted / This turn /
// This session switch, Rewind, Undo Rewind, and Collapse All; the file list
// for two or more files; then each file's diff with line numbers, collapsible
// and markable as Viewed. Keyboard review: j/k change blocks, J/K files,
// v Viewed, x collapse, s stage or unstage, o open in the editor.
//
// It stands in the pane grid beside terminals, so it answers the few things
// the grid and window ask of any pane.
FocusScope {
    id: pane

    property string paneId: ""
    property bool dimmed: false
    property alias model: changes
    // What the grid and window read from a pane.
    readonly property bool isChangesPane: true
    readonly property string workingDirectory: changes.repositoryRoot
    readonly property string branch: ""
    readonly property bool inWorktree: false
    readonly property string paneTitle: changes.title
    function hasRunningProcess() { return false }
    function foregroundProcess() { return "" }
    function openFind() {}

    signal openFile(string path)

    // The display row keyboard review acts from: the last row a key moved to.
    property int cursor: -1
    readonly property int lineHeight: 18
    readonly property string mono: config.fontFamily.length > 0 ? config.fontFamily : "monospace"

    ChangesModel {
        id: changes
        active: pane.visible
        onScrollRequested: (row) => { list.scrollRow = row; Qt.callLater(list.settle) }
        onFailed: (title, message) => { failure.title = title; failure.text = message; failure.open() }
    }

    function statusColor(letter) {
        switch (letter) {
        case "M": return appTheme.warning
        case "A": return appTheme.success
        case "D": return appTheme.error
        case "R": case "C": return appTheme.accent
        case "U": return appTheme.palette(5)
        default: return appTheme.foreground
        }
    }
    function escaped(s) {
        return s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
    }
    function detab(s) { return s.replace(/\t/g, "    ") }

    // --- keyboard review --------------------------------------------------------------
    function topRow() {
        const i = list.indexAt(10, list.contentY + 1)
        return i >= 0 ? i : 0
    }
    // The cursor while it is on screen, otherwise the row at the top.
    function anchorRow() {
        const top = topRow()
        const bottom = list.indexAt(10, list.contentY + list.height - 2)
        if (cursor >= top && (bottom < 0 || cursor <= bottom)) return cursor
        return top
    }
    function moveTo(row, quarter) {
        if (row < 0) return
        cursor = row
        if (quarter) {
            list.positionViewAtIndex(row, ListView.Beginning)
            list.contentY = Math.max(list.originY, list.contentY - list.height / 4)
        } else {
            list.positionViewAtIndex(row, ListView.Beginning)
        }
    }
    function scrollBy(dy) {
        const max = Math.max(list.originY, list.originY + list.contentHeight - list.height)
        list.contentY = Math.max(list.originY, Math.min(max, list.contentY + dy))
    }
    function handleKey(event) {
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) return false
        const shift = event.modifiers & Qt.ShiftModifier
        const page = list.height - lineHeight
        switch (event.key) {
        case Qt.Key_J:
            if (shift) moveTo(changes.nextFileRow(anchorRow(), true), false)
            else moveTo(changes.nextBlockRow(anchorRow(), true), true)
            return true
        case Qt.Key_K:
            if (shift) moveTo(changes.nextFileRow(anchorRow() + 1, false), false)
            else moveTo(changes.nextBlockRow(anchorRow(), false), true)
            return true
        case Qt.Key_V: {
            const path = changes.pathAt(anchorRow())
            if (path.length === 0) return true
            const viewed = !changes.isViewed(path)
            changes.setViewed(path, viewed)
            // Marking a file Viewed moves on to the next one not yet viewed.
            if (viewed) moveTo(changes.nextUnviewedRow(path), false)
            else moveTo(changes.fileRow(path), false)
            return true
        }
        case Qt.Key_X: {
            const path = changes.pathAt(anchorRow())
            if (path.length > 0) { changes.toggleCollapsed(path); moveTo(changes.fileRow(path), false) }
            return true
        }
        case Qt.Key_S: {
            const path = changes.pathAt(anchorRow())
            if (path.length > 0) changes.stageToggle(path)
            return true
        }
        case Qt.Key_O: {
            const path = changes.pathAt(anchorRow())
            if (path.length > 0) pane.openFile(changes.absolutePath(path))
            return true
        }
        case Qt.Key_Down: scrollBy(3 * lineHeight); return true
        case Qt.Key_Up: scrollBy(-3 * lineHeight); return true
        case Qt.Key_PageDown: scrollBy(page); return true
        case Qt.Key_PageUp: scrollBy(-page); return true
        case Qt.Key_Space: scrollBy(shift ? -page : page); return true
        case Qt.Key_Home: list.positionViewAtBeginning(); return true
        case Qt.Key_End: list.positionViewAtEnd(); return true
        }
        return false
    }
    Keys.onPressed: (event) => { if (handleKey(event)) event.accepted = true }

    Rectangle {
        anchors.fill: parent
        color: appTheme.background
    }
    TapHandler { onTapped: pane.forceActiveFocus() }

    // --- the bar ---------------------------------------------------------------------
    component BarButton: Rectangle {
        id: bb
        property string label
        property string tip
        signal clicked()
        implicitWidth: bbText.implicitWidth + 16
        implicitHeight: 22
        radius: Math.min(4, appTheme.radius)
        color: bbHover.hovered && enabled ? Qt.lighter(appTheme.mantle, 1.4) : appTheme.mantle
        border.color: appTheme.surface0
        opacity: enabled ? 1 : 0.5
        Text {
            id: bbText
            anchors.centerIn: parent
            text: bb.label
            color: appTheme.foreground
            font.pixelSize: 11
        }
        HoverHandler { id: bbHover }
        TapHandler { onTapped: if (bb.enabled) bb.clicked() }
        ToolTip.visible: bbHover.hovered && tip.length > 0
        ToolTip.delay: 600
        ToolTip.text: tip
    }

    Rectangle {
        id: bar
        width: parent.width
        height: 34
        color: appTheme.mantle
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: appTheme.surface0 }

        // Short labels when the switch and the buttons would collide.
        readonly property bool tight: (changes.offersScopes ? scopes.implicitWidth : 0) + 420 > width

        // The scope switch, as a segmented control.
        Row {
            id: scopes
            visible: changes.offersScopes
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            Repeater {
                model: changes.scopeTitles
                delegate: Rectangle {
                    id: seg
                    required property string modelData
                    required property int index
                    readonly property bool selected: changes.scope === index
                    width: segText.implicitWidth + 20
                    height: 22
                    color: selected ? appTheme.surface1 : segHover.hovered ? appTheme.surface0 : appTheme.mantle
                    border.color: appTheme.surface0
                    radius: index === 0 || index === 2 ? Math.min(4, appTheme.radius) : 0
                    Text {
                        id: segText
                        anchors.centerIn: parent
                        text: seg.modelData
                        color: appTheme.foreground
                        opacity: seg.selected ? 1 : 0.7
                        font.pixelSize: 11
                        font.weight: seg.selected ? Font.DemiBold : Font.Normal
                    }
                    HoverHandler { id: segHover }
                    TapHandler { onTapped: { changes.scope = seg.index; pane.cursor = -1 } }
                }
            }
        }
        Text {
            visible: !changes.offersScopes
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            text: changes.title
            color: appTheme.foreground
            font.pixelSize: 12
            font.weight: Font.DemiBold
        }

        Row {
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8
            BarButton {
                visible: changes.showsUndoRewind
                enabled: changes.undoRewindEnabled
                label: bar.tight ? qsTr("Undo") : qsTr("Undo Rewind")
                tip: changes.undoRewindToolTip
                onClicked: changes.undoRewind()
            }
            BarButton {
                visible: changes.showsRewind
                enabled: changes.rewindEnabled
                label: qsTr("Rewind…")
                tip: changes.rewindToolTip
                onClicked: rewindDialog.ask()
            }
            BarButton {
                visible: changes.fileCount > 0
                label: bar.tight ? (changes.allCollapsed ? "\u229e" : "\u229f")
                       : changes.allCollapsed ? qsTr("Expand All") : qsTr("Collapse All")
                tip: bar.tight ? (changes.allCollapsed ? qsTr("Expand All") : qsTr("Collapse All")) : ""
                onClicked: changes.toggleAllCollapsed()
            }
        }
    }

    Rectangle {
        id: noteBar
        visible: changes.note.length > 0
        anchors.top: bar.bottom
        width: parent.width
        height: visible ? 26 : 0
        color: appTheme.surface0
        Text {
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            text: changes.note
            color: appTheme.foreground
            font.pixelSize: 11
        }
        Text {
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            text: "×"
            color: appTheme.foreground
            TapHandler { onTapped: changes.clearNote() }
        }
    }

    Text {
        anchors.centerIn: list
        visible: changes.fileCount === 0
        text: changes.message
        color: changes.error.length > 0 ? appTheme.error : appTheme.overlay0
        font.pixelSize: 13
        width: Math.min(implicitWidth, list.width - 40)
        wrapMode: Text.WordWrap
        horizontalAlignment: Text.AlignHCenter
    }

    // --- the rows --------------------------------------------------------------------
    ListView {
        id: list
        anchors.top: noteBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        clip: true
        model: changes
        boundsBehavior: Flickable.StopAtBounds
        reuseItems: true
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        // A refresh rebuilds the rows; keep the reader where they were,
        // unless the model asked to show a file, which wins.
        property real keptY: 0
        property int scrollRow: -1
        function settle() {
            if (scrollRow >= 0) {
                positionViewAtIndex(scrollRow, ListView.Beginning)
                pane.cursor = scrollRow
                scrollRow = -1
                return
            }
            const max = Math.max(originY, originY + contentHeight - height)
            contentY = Math.max(originY, Math.min(keptY, max))
        }
        Connections {
            target: changes
            function onModelAboutToBeReset() { list.keptY = list.contentY }
            function onModelReset() { Qt.callLater(list.settle) }
        }

        delegate: DelegateChooser {
            role: "kind"

            DelegateChoice {
                roleValue: "listTotal"
                delegate: Item {
                    required property string text
                    width: ListView.view.width
                    height: 30
                    Text {
                        x: 14
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 4
                        text: parent.text
                        color: appTheme.overlay0
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                    }
                }
            }

            DelegateChoice {
                roleValue: "listFile"
                delegate: Rectangle {
                    id: lf
                    required property string path
                    required property string status
                    required property int added
                    required property int removed
                    required property bool viewed
                    width: ListView.view.width
                    height: 22
                    color: lfHover.hovered ? appTheme.surface0 : "transparent"
                    HoverHandler { id: lfHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: { pane.moveTo(changes.fileRow(lf.path), false); pane.forceActiveFocus() } }
                    Text {
                        id: lfStatus
                        x: 14
                        width: 16
                        anchors.verticalCenter: parent.verticalCenter
                        text: lf.status
                        color: pane.statusColor(lf.status)
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                    }
                    Text {
                        anchors.left: lfStatus.right
                        anchors.right: lfCounts.left
                        anchors.rightMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        text: lf.path
                        color: appTheme.foreground
                        opacity: lf.viewed ? 0.5 : 1
                        font.pixelSize: 12
                        elide: Text.ElideMiddle
                    }
                    Text {
                        id: lfCounts
                        anchors.right: parent.right
                        anchors.rightMargin: 14
                        anchors.verticalCenter: parent.verticalCenter
                        textFormat: Text.StyledText
                        text: "<font color='" + appTheme.success + "'>+" + lf.added + "</font> <font color='"
                              + appTheme.error + "'>−" + lf.removed + "</font>"
                        font.pixelSize: 11
                        font.family: pane.mono
                    }
                }
            }

            DelegateChoice {
                roleValue: "file"
                delegate: Rectangle {
                    id: fh
                    required property int index
                    required property string path
                    required property string status
                    required property string statusName
                    required property string originalPath
                    required property int added
                    required property int removed
                    required property bool collapsed
                    required property bool viewed
                    required property bool conflicted
                    readonly property bool current: changes.pathAt(pane.cursor) === path && pane.cursor >= 0
                    width: ListView.view.width
                    height: 34
                    color: appTheme.mantle
                    Rectangle { width: parent.width; height: 1; color: appTheme.surface0 }
                    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: appTheme.surface0 }
                    // The file keyboard review acts on.
                    Rectangle { visible: fh.current; width: 3; height: parent.height; color: appTheme.accent }
                    HoverHandler { id: fhHover }
                    TapHandler {
                        onTapped: { changes.toggleCollapsed(fh.path); pane.cursor = changes.fileRow(fh.path); pane.forceActiveFocus() }
                    }

                    Text {
                        id: chevron
                        x: 10
                        width: 14
                        anchors.verticalCenter: parent.verticalCenter
                        text: fh.collapsed ? "▸" : "▾"
                        color: appTheme.overlay0
                        font.pixelSize: 12
                    }
                    Text {
                        id: fhStatus
                        anchors.left: chevron.right
                        width: 16
                        anchors.verticalCenter: parent.verticalCenter
                        text: fh.status
                        color: pane.statusColor(fh.status)
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                        ToolTip.visible: fhHover.hovered && fhStatusHover.hovered
                        ToolTip.text: fh.statusName
                        HoverHandler { id: fhStatusHover }
                    }
                    Text {
                        anchors.left: fhStatus.right
                        anchors.right: fhTrailing.left
                        anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        textFormat: Text.StyledText
                        elide: Text.ElideMiddle
                        text: (fh.originalPath.length > 0
                               ? "<font color='" + appTheme.overlay0 + "'>" + pane.escaped(fh.originalPath) + " → </font>" : "")
                              + pane.escaped(fh.path)
                        color: appTheme.foreground
                        font.pixelSize: 12
                        font.weight: Font.Medium
                    }
                    Row {
                        id: fhTrailing
                        anchors.right: parent.right
                        anchors.rightMargin: 12
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 12
                        Text {
                            visible: !fh.conflicted
                            anchors.verticalCenter: parent.verticalCenter
                            textFormat: Text.StyledText
                            text: "<font color='" + appTheme.success + "'>+" + fh.added + "</font> <font color='"
                                  + appTheme.error + "'>−" + fh.removed + "</font>"
                            font.pixelSize: 11
                            font.family: pane.mono
                        }
                        // Viewed (v)
                        Row {
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 5
                            Rectangle {
                                anchors.verticalCenter: parent.verticalCenter
                                width: 13
                                height: 13
                                radius: 3
                                color: fh.viewed ? appTheme.accent : "transparent"
                                border.color: fh.viewed ? appTheme.accent : appTheme.overlay0
                                Text {
                                    anchors.centerIn: parent
                                    visible: fh.viewed
                                    text: "✓"
                                    color: appTheme.accentForeground
                                    font.pixelSize: 10
                                    font.bold: true
                                }
                            }
                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                text: qsTr("Viewed")
                                color: appTheme.foreground
                                opacity: 0.8
                                font.pixelSize: 11
                            }
                            HoverHandler { id: viewedHover; cursorShape: Qt.PointingHandCursor }
                            TapHandler { onTapped: changes.setViewed(fh.path, !fh.viewed) }
                            ToolTip.visible: viewedHover.hovered
                            ToolTip.delay: 600
                            ToolTip.text: qsTr("Mark as viewed (v)")
                        }
                        // Open File (o)
                        Text {
                            visible: fh.status !== "D"
                            anchors.verticalCenter: parent.verticalCenter
                            text: "↗"
                            color: openHover.hovered ? appTheme.foreground : appTheme.overlay0
                            font.pixelSize: 14
                            HoverHandler { id: openHover; cursorShape: Qt.PointingHandCursor }
                            TapHandler { onTapped: pane.openFile(changes.absolutePath(fh.path)) }
                            ToolTip.visible: openHover.hovered
                            ToolTip.delay: 600
                            ToolTip.text: qsTr("Open File (o)")
                        }
                    }
                }
            }

            DelegateChoice {
                roleValue: "line"
                delegate: Rectangle {
                    id: ln
                    required property int index
                    required property string rowKind
                    required property int number
                    required property int oldNumber
                    required property string text
                    required property string conflict
                    required property int emphasisStart
                    required property int emphasisLength
                    readonly property bool isAdded: rowKind === "added"
                    readonly property bool isRemoved: rowKind === "removed"
                    readonly property bool isHeader: rowKind === "hunk" || rowKind === "separator"
                    readonly property color tint: conflict === "ours" ? appTheme.success
                                                  : conflict === "theirs" ? appTheme.accent
                                                  : conflict === "base" ? appTheme.overlay0
                                                  : conflict === "marker" ? appTheme.palette(5)
                                                  : isAdded ? appTheme.success : isRemoved ? appTheme.error : "transparent"
                    width: ListView.view.width
                    height: pane.lineHeight
                    color: isHeader ? Qt.rgba(appTheme.accent.r, appTheme.accent.g, appTheme.accent.b, 0.08)
                           : tint.a > 0 ? Qt.rgba(tint.r, tint.g, tint.b, 0.12) : "transparent"
                    // A thin bar beside the change block the cursor is on.
                    Rectangle { visible: pane.cursor === ln.index; width: 3; height: parent.height; color: appTheme.accent }

                    // Gutter: old and new line numbers.
                    Text {
                        id: oldNo
                        x: 4
                        width: 40
                        anchors.verticalCenter: parent.verticalCenter
                        horizontalAlignment: Text.AlignRight
                        text: ln.oldNumber > 0 ? ln.oldNumber : ""
                        color: appTheme.overlay0
                        font.family: pane.mono
                        font.pixelSize: 11
                    }
                    Text {
                        id: newNo
                        anchors.left: oldNo.right
                        width: 40
                        anchors.verticalCenter: parent.verticalCenter
                        horizontalAlignment: Text.AlignRight
                        text: ln.number > 0 ? ln.number : ""
                        color: appTheme.overlay0
                        font.family: pane.mono
                        font.pixelSize: 11
                    }
                    Text {
                        id: sign
                        anchors.left: newNo.right
                        anchors.leftMargin: 8
                        width: 12
                        anchors.verticalCenter: parent.verticalCenter
                        text: ln.isAdded ? "+" : ln.isRemoved ? "−" : ""
                        color: ln.tint
                        font.family: pane.mono
                        font.pixelSize: 12
                    }
                    Text {
                        anchors.left: sign.right
                        anchors.right: parent.right
                        anchors.rightMargin: 8
                        anchors.verticalCenter: parent.verticalCenter
                        clip: true
                        elide: Text.ElideNone
                        // Changed characters of a paired line get a stronger tint.
                        textFormat: ln.emphasisStart >= 0 ? Text.RichText : Text.PlainText
                        text: {
                            if (ln.rowKind === "separator") return "⋯"
                            const t = pane.detab(ln.text)
                            if (ln.emphasisStart < 0) return t
                            const raw = ln.text
                            const before = pane.escaped(pane.detab(raw.substring(0, ln.emphasisStart)))
                            const mid = pane.escaped(pane.detab(raw.substring(ln.emphasisStart, ln.emphasisStart + ln.emphasisLength)))
                            const after = pane.escaped(pane.detab(raw.substring(ln.emphasisStart + ln.emphasisLength)))
                            const c = ln.tint
                            const bg = "rgba(" + Math.round(c.r * 255) + "," + Math.round(c.g * 255) + ","
                                       + Math.round(c.b * 255) + ",0.35)"
                            return "<span style='white-space:pre'>" + before + "<span style='background-color:" + bg + "'>"
                                   + mid + "</span>" + after + "</span>"
                        }
                        color: ln.isHeader ? appTheme.overlay0 : appTheme.foreground
                        font.family: pane.mono
                        font.pixelSize: 12
                        font.italic: ln.rowKind === "hunk"
                    }
                }
            }

            DelegateChoice {
                roleValue: "more"
                delegate: Rectangle {
                    id: more
                    required property string path
                    required property int remaining
                    width: ListView.view.width
                    height: 28
                    color: moreHover.hovered ? appTheme.surface0 : "transparent"
                    Text {
                        anchors.centerIn: parent
                        text: qsTr("Show %1 more lines").arg(more.remaining)
                        color: appTheme.accent
                        font.pixelSize: 12
                    }
                    HoverHandler { id: moreHover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: changes.showFullDiff(more.path) }
                }
            }

            DelegateChoice {
                roleValue: "empty"
                delegate: Item {
                    required property string text
                    width: ListView.view.width
                    height: 30
                    Text {
                        x: 40
                        anchors.verticalCenter: parent.verticalCenter
                        text: parent.text
                        color: appTheme.overlay0
                        font.pixelSize: 12
                        font.italic: true
                    }
                }
            }

            DelegateChoice {
                roleValue: "gap"
                delegate: Item { width: ListView.view.width; height: 12 }
            }
        }
    }

    // A dim veil over a pane that isn't focused, as terminals have.
    Rectangle {
        anchors.fill: parent
        visible: pane.dimmed
        color: appTheme.background
        opacity: 0.25
    }

    // --- dialogs ---------------------------------------------------------------------
    Dialog {
        id: rewindDialog
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        implicitWidth: Math.min(460, (parent ? parent.width : 520) - 80)
        Material.roundedScale: appTheme.radius
        property string message: ""
        function ask() {
            const c = changes.rewindConfirmation()
            title = c.title
            message = c.message
            notify.checked = true
            open()
        }
        Column {
            width: rewindDialog.availableWidth
            spacing: 12
            Label {
                width: parent.width
                text: rewindDialog.message
                wrapMode: Text.WordWrap
            }
            CheckBox {
                id: notify
                text: qsTr("Notify the agent")
                checked: true
            }
        }
        footer: DialogButtonBox {
            Button { text: qsTr("Cancel"); flat: true; DialogButtonBox.buttonRole: DialogButtonBox.RejectRole }
            Button {
                text: qsTr("Rewind")
                flat: true
                Material.foreground: appTheme.error
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
        onAccepted: changes.rewind(notify.checked)
        onClosed: pane.forceActiveFocus()
    }

    Dialog {
        id: failure
        property string text: ""
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        standardButtons: Dialog.Ok
        implicitWidth: Math.min(460, (parent ? parent.width : 520) - 80)
        Material.roundedScale: appTheme.radius
        Label { width: failure.availableWidth; text: failure.text; wrapMode: Text.WordWrap }
        onClosed: pane.forceActiveFocus()
    }
}
