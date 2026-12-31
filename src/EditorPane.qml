import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import Cortland

// The built-in editor, a pane in the grid beside terminals, as on the Mac:
// line numbers, syntax colors (tree-sitter for Swift, Go, Rust, Python,
// JS/TS, and Markdown), live reload with Reload / Keep Mine, Format
// Document, Send Selection to Agent, and Markdown read mode with wikilinks.
//
// Keys: Ctrl+S save, Ctrl+/ comment, Ctrl+] and Ctrl+[ indent and outdent,
// Tab and Shift+Tab, Ctrl+Shift+L send the selection to an agent,
// Ctrl+Shift+M read mode, Ctrl+Shift+Alt+I format, Ctrl+Shift+F find, Ctrl+H
// find and replace.
FocusScope {
    id: pane

    property string paneId: ""
    property bool dimmed: false
    property alias document: doc
    // What the grid and window read from a pane.
    readonly property bool isChangesPane: false
    readonly property bool isEditorPane: true
    readonly property bool isTerminal: false
    readonly property string workingDirectory: doc.directory
    readonly property string branch: ""
    readonly property bool inWorktree: false
    readonly property string paneTitle: (doc.modified ? "● " : "") + doc.fileName
    readonly property bool modified: doc.modified
    readonly property string filePath: doc.path
    property bool readMode: false
    function hasRunningProcess() { return false }
    function foregroundProcess() { return "" }
    function openFind() {
        if (readMode) setReadMode(false)
        findBar.open()
    }
    // Find with the replace row showing, where the file can be written.
    function openReplace() {
        if (doc.isImage || doc.loadError.length > 0) return
        openFind()
        if (!findBar.canReplace) return
        findBar.replaceShown = true
        if (findField.text.length > 0) replaceField.forceActiveFocus()
    }
    Shortcut {
        sequence: "Ctrl+H"
        enabled: pane.activeFocus
        onActivated: pane.openReplace()
    }

    // The header's close button: the window asks first about unsaved edits.
    signal closeRequested()
    // A reader link that isn't a web, mail, or local file link.
    signal confirmLink(string url)

    readonly property string mono: config.editorFontFamily.length > 0 ? config.editorFontFamily
                                   : config.fontFamily.length > 0 ? config.fontFamily : "monospace"
    // Points, like the terminal's [font] size, with the interface scale
    // taken back out so equal settings give equal text.
    readonly property real textSize: config.editorFontSize / config.uiScale
    readonly property color selection: Qt.alpha(Qt.color(appTheme.accent), 0.35)

    EditorDocument {
        id: doc
        textDocument: edit.textDocument
        liveReload: config.editorLiveReload
        property bool wasAtBottom: false
        onAboutToReload: wasAtBottom = flick.atYEnd && flick.contentHeight > flick.height
        onReloaded: {
            if (wasAtBottom) Qt.callLater(() => { flick.contentY = Math.max(0, flick.contentHeight - flick.height) })
            if (pane.readMode) pane.renderReader()
        }
        onOpenFinished: (ok) => {
            if (!ok) return
            pane.setReadMode(config.editorMarkdownReadMode && doc.isMarkdown && !(pane.pendingOpenLine > 0))
            if (pane.pendingOpenLine > 0) Qt.callLater(pane.navigate, pane.pendingOpenLine, pane.pendingOpenColumn || 1)
        }
        onSaveFinished: (r) => pane.handleSaveResult(r, pane.pendingSaveToUtf8)
        onFormatFinished: (title, error, caret) => {
            if (title.length > 0) pane.alert(title, error)
            else edit.cursorPosition = Math.min(caret, edit.length)
        }
        onNotice: (title, text) => pane.alert(title, text)
    }

    property int pendingOpenLine: 0
    property int pendingOpenColumn: 1
    property bool pendingSaveToUtf8: false

    // Opens `path`, at `line` (and `column`) when above 0.
    function openPath(path, line, column) {
        pendingOpenLine = line || 0
        pendingOpenColumn = column || 1
        if (!doc.open(path)) return false
        if (!doc.opening) {
            setReadMode(config.editorMarkdownReadMode && doc.isMarkdown && !(line > 0))
            if (line > 0) Qt.callLater(navigate, line, column || 1)
        }
        return true
    }

    // The caret on `line`:`column`, scrolled to a third of the way down.
    function navigate(line, column) {
        if (readMode) setReadMode(false)
        const pos = doc.positionOf(line, column || 1)
        if (pos < 0) return
        edit.cursorPosition = pos
        const r = edit.positionToRectangle(pos)
        flick.contentY = Math.max(0, Math.min(flick.contentHeight - flick.height, r.y - flick.height / 3))
        edit.forceActiveFocus()
    }

    function applyColors() {
        doc.setColors({
            text: appTheme.foreground,
            comment: appTheme.overlay0,
            keyword: appTheme.palette(5),
            string: appTheme.palette(2),
            number: appTheme.palette(6),
            function: appTheme.palette(4),
            type: appTheme.palette(3),
            search: Qt.rgba(appTheme.warning.r, appTheme.warning.g, appTheme.warning.b, 0.35)
        })
        if (readMode) renderReader()
    }
    Connections {
        target: appTheme
        function onChanged() { pane.applyColors() }
    }
    Component.onCompleted: applyColors()

    onActiveFocusChanged: if (activeFocus && !edit.activeFocus && !findBar.visible) {
        if (readMode) reader.forceActiveFocus()
        else edit.forceActiveFocus()
    }

    // --- saving -----------------------------------------------------------------------------
    // How a save() ended, its question answered: saved, or not (it failed, or
    // the question was cancelled). Can come after save() returns, and twice.
    signal saveSettled(bool ok)
    // A save is about to ask something, or say why it failed.
    signal saveNeedsPerson()

    function handleSaveResult(r, toUtf8) {
        if (r !== "") saveNeedsPerson()
        if (r === "external") {
            ask(qsTr("%1 changed on disk").arg(doc.fileName),
                qsTr("Something else modified this file after you opened it. Saving replaces those changes with what's in the editor. Cancel to keep them, then reload the file to see them."),
                qsTr("Overwrite"), () => pane.save(true, toUtf8))
            askDialog.aboutSave = true
        } else if (r === "encoding") {
            ask(qsTr("Save %1 as UTF-8?").arg(doc.fileName),
                qsTr("This file was opened as %1, and some of the text in it can't be written in that encoding. Saving converts the file to UTF-8.").arg(doc.encodingName),
                qsTr("Save as UTF-8"), () => pane.save(true, true))
            askDialog.aboutSave = true
        } else if (r.startsWith("error:")) {
            alert(qsTr("Couldn't save %1").arg(doc.fileName), r.substring(6))
            saveSettled(false)
        } else {
            saveSettled(true)
        }
    }
    function save(overwrite, toUtf8) {
        if (doc.isImage) return true  // a picture has nothing to save
        askDialog.aboutSave = false  // this save asks again if it needs to
        pendingSaveToUtf8 = !!toUtf8
        const r = doc.save(!!overwrite, !!toUtf8)
        if (r === "pending") return true
        handleSaveResult(r, !!toUtf8)
        return r === ""
    }

    // --- read mode ----------------------------------------------------------------------------
    function setReadMode(on) {
        const next = on && doc.isMarkdown
        if (next) renderReader()
        readMode = next
        Qt.callLater(() => {
            if (pane.readMode) reader.forceActiveFocus()
            // Not from the find bar, which may have just opened on leaving read mode.
            else if (!findField.activeFocus && !replaceField.activeFocus) edit.forceActiveFocus()
        })
    }
    function toggleReadMode() { if (doc.isMarkdown) setReadMode(!readMode) }
    // Send Selection to Agent, after whatever had focus (the palette) lets go.
    function sendSelection() { selectionTimer.restart() }
    Timer { id: selectionTimer; interval: 150; onTriggered: selectionPrompt.show() }
    function renderReader() {
        const y = readerFlick.contentY
        doc.renderReader(reader.textDocument, {
            fontFamily: Qt.application.font.family,
            codeFamily: pane.mono,
            fontSize: pane.textSize + 2,
            text: appTheme.foreground,
            secondary: appTheme.subtext0,
            muted: appTheme.overlay0,
            link: appTheme.accent,
            codeBackground: appTheme.surface0
        })
        reader.updateFills()
        Qt.callLater(() => { readerFlick.contentY = Math.min(y, Math.max(0, readerFlick.contentHeight - readerFlick.height)) })
    }
    function followLink(link) {
        const local = doc.linkTarget(link)
        if (local.length > 0) {
            // Opening replaces the buffer, so not over unsaved edits.
            if (doc.modified) {
                pane.alert(qsTr("Unsaved changes"), qsTr("Save %1 before following a link from it.").arg(doc.fileName))
                return
            }
            // Following links is reading: the next note opens rendered too.
            if (pane.openPath(local, 0, 0)) pane.setReadMode(true)
        } else if (/^(https?|mailto):/i.test(link)) {
            Qt.openUrlExternally(link)
        } else {
            pane.confirmLink(link)
        }
    }

    // --- line editing -------------------------------------------------------------------------
    function selectionStart() { return Math.min(edit.selectionStart, edit.selectionEnd) }
    function selectionEnd() { return Math.max(edit.selectionStart, edit.selectionEnd) }
    function applySelection(sel) {
        if (!sel || sel.start === undefined) return
        if (sel.start === sel.end) edit.cursorPosition = sel.start
        else edit.select(sel.start, sel.end)
    }
    function formatDocument() { if (doc.canFormat && !readMode) doc.format(edit.cursorPosition) }

    function handleKey(event) {
        const ctrl = event.modifiers & Qt.ControlModifier
        const shift = event.modifiers & Qt.ShiftModifier
        const alt = event.modifiers & Qt.AltModifier
        if (ctrl && !shift && !alt && event.key === Qt.Key_S) {
            if (!doc.readOnly) save(false, false)
            return true
        }
        if (ctrl && !alt && event.key === Qt.Key_Slash) {
            if (!doc.readOnly) applySelection(doc.toggleComment(selectionStart(), selectionEnd()))
            return true
        }
        if (ctrl && !shift && !alt && (event.key === Qt.Key_BracketRight || event.key === Qt.Key_BracketLeft)) {
            if (!doc.readOnly) applySelection(doc.reindent(selectionStart(), selectionEnd(), event.key === Qt.Key_BracketRight))
            return true
        }
        if (ctrl && shift && !alt && event.key === Qt.Key_L) { selectionPrompt.show(); return true }
        if (ctrl && shift && !alt && event.key === Qt.Key_M) { toggleReadMode(); return true }
        if (ctrl && shift && alt && event.key === Qt.Key_I) { formatDocument(); return true }
        if (!ctrl && !alt && (event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab)) {
            if (!doc.readOnly) applySelection(doc.tab(selectionStart(), selectionEnd(), event.key === Qt.Key_Backtab || shift))
            return true
        }
        if (!ctrl && !alt && (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)) {
            if (!doc.readOnly) applySelection(doc.newline(selectionStart(), selectionEnd()))
            return true
        }
        if (event.key === Qt.Key_Escape && doc.searchTerm.length > 0) { doc.searchTerm = ""; return true }
        return false
    }

    // --- dialogs ------------------------------------------------------------------------------
    function alert(title, text) {
        askDialog.dropSaveQuestion()
        askDialog.title = title
        askDialog.text = text
        askDialog.okText = ""
        askDialog.action = null
        askDialog.open()
    }
    function ask(title, text, okText, action) {
        askDialog.dropSaveQuestion()
        askDialog.title = title
        askDialog.text = text
        askDialog.okText = okText
        askDialog.action = action
        askDialog.open()
    }

    Rectangle {
        anchors.fill: parent
        color: appTheme.background
    }

    // --- the bar ----------------------------------------------------------------------------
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

        Row {
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - buttons.width - 36
            spacing: 6
            clip: true
            Text {
                text: "●"
                visible: doc.modified
                color: appTheme.warning
                font.pixelSize: 9
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                id: nameText
                text: doc.fileName
                color: appTheme.foreground
                font.pixelSize: 12
                font.weight: Font.DemiBold
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                width: Math.max(0, parent.width - nameText.width - 20)
                text: {
                    const home = desktop.homePath()
                    const d = doc.directory
                    return d.startsWith(home) ? "~" + d.substring(home.length) : d
                }
                color: appTheme.overlay0
                font.pixelSize: 11
                elide: Text.ElideMiddle
                anchors.verticalCenter: parent.verticalCenter
            }
        }

        Row {
            id: buttons
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8
            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: doc.opening || doc.saving
                text: doc.opening ? qsTr("Opening…") : qsTr("Saving…")
                color: appTheme.accent
                font.pixelSize: 11
            }
            Rectangle {
                id: readOnlyBadge
                anchors.verticalCenter: parent.verticalCenter
                visible: doc.readOnly && !doc.opening && doc.loadError.length === 0
                implicitWidth: readOnlyLabel.implicitWidth + 14
                implicitHeight: 20
                radius: Math.min(4, appTheme.radius)
                color: appTheme.surface0
                border.color: appTheme.surface1
                Text {
                    id: readOnlyLabel
                    anchors.centerIn: parent
                    text: doc.readOnlyReason.length > 0
                          ? qsTr("Read-only (%1)").arg(doc.readOnlyReason)
                          : qsTr("Read-only")
                    color: appTheme.warning
                    font.pixelSize: 11
                }
                HoverHandler { id: roHover }
                ToolTip.visible: roHover.hovered && doc.readOnlyReason.length > 0
                ToolTip.delay: 400
                ToolTip.text: doc.readOnlyReason
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: !pane.readMode && !doc.opening && doc.loadError.length === 0 && !doc.isImage && pane.width > 420
                text: {
                    const lc = doc.lineColumn(edit.cursorPosition)
                    return qsTr("Ln %1, Col %2").arg(lc.line).arg(lc.column)
                }
                color: appTheme.overlay0
                font.pixelSize: 11
                font.features: { "tnum": 1 }
            }
            BarButton {
                visible: doc.isMarkdown
                label: pane.readMode ? qsTr("Edit") : qsTr("Read")
                tip: pane.readMode ? qsTr("Switch to the editor (Ctrl+Shift+M)") : qsTr("Read the rendered Markdown (Ctrl+Shift+M)")
                onClicked: pane.toggleReadMode()
            }
            BarButton {
                visible: doc.canFormat && !pane.readMode
                enabled: !doc.formatting
                label: doc.formatting ? qsTr("Formatting…") : qsTr("Format")
                tip: qsTr("Format Document (Ctrl+Shift+Alt+I)")
                onClicked: pane.formatDocument()
            }
            BarButton {
                label: "✕"
                tip: qsTr("Close Pane (Ctrl+Shift+Alt+W)")
                onClicked: pane.closeRequested()
            }
        }
    }

    // Changed on disk while there are unsaved edits.
    Rectangle {
        id: changeBar
        anchors.top: bar.bottom
        width: parent.width
        height: doc.externalChange ? 34 : 0
        visible: height > 0
        color: appTheme.surface0
        Text {
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - changeButtons.width - 36
            text: qsTr("%1 changed on disk. Reload it, or keep your unsaved edits?").arg(doc.fileName)
            color: appTheme.foreground
            font.pixelSize: 12
            elide: Text.ElideMiddle
        }
        Row {
            id: changeButtons
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 6
            BarButton { label: qsTr("Reload"); onClicked: doc.reload() }
            BarButton { label: qsTr("Keep Mine"); onClicked: doc.keepMine() }
        }
    }

    // Edits an earlier editor never saved: Cortland crashed or was killed.
    Rectangle {
        id: recoveryBar
        objectName: "editorRecoveryBar"
        anchors.top: changeBar.bottom
        width: parent.width
        height: doc.recoveryAvailable ? 34 : 0
        visible: height > 0
        color: appTheme.surface0
        Text {
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - recoveryButtons.width - 36
            text: qsTr("Recover unsaved edits from %1?")
                    .arg(doc.recoverySavedAt.toLocaleString(Qt.locale(), Locale.ShortFormat))
            color: appTheme.foreground
            font.pixelSize: 12
            elide: Text.ElideRight
        }
        Row {
            id: recoveryButtons
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 6
            BarButton {
                objectName: "editorRecover"
                label: qsTr("Recover")
                tip: qsTr("Put them in the editor, unsaved")
                onClicked: doc.recover()
            }
            BarButton {
                objectName: "editorDiscardRecovery"
                label: qsTr("Discard")
                tip: qsTr("Delete them and keep the file as it is")
                onClicked: doc.discardRecovery()
            }
        }
    }

    // --- the editor ---------------------------------------------------------------------------
    Item {
        id: body
        anchors.top: recoveryBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        visible: !pane.readMode && doc.loadError.length === 0 && !doc.isImage

        LineGutter {
            id: gutter
            width: neededWidth
            height: parent.height
            document: edit.textDocument
            contentY: flick.contentY
            textTop: edit.topPadding
            font: edit.font
            color: appTheme.overlay0
            currentColor: appTheme.subtext0
            currentLine: doc.lineColumn(edit.cursorPosition).line - 1
        }

        Flickable {
            id: flick
            anchors.left: gutter.right
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar { }
            ScrollBar.horizontal: ScrollBar { visible: !config.editorWordWrap }

            TextArea.flickable: TextArea {
                id: edit
                readOnly: doc.readOnly
                textFormat: TextEdit.PlainText
                wrapMode: config.editorWordWrap ? TextEdit.Wrap : TextEdit.NoWrap
                font.family: pane.mono
                font.pointSize: pane.textSize
                color: appTheme.foreground
                selectionColor: pane.selection
                selectedTextColor: appTheme.foreground
                selectByMouse: true
                persistentSelection: true
                tabStopDistance: fm.advanceWidth("    ")
                leftPadding: 4
                rightPadding: 16
                topPadding: 8
                bottomPadding: 8
                background: null
                Material.accent: appTheme.accent
                Keys.onPressed: (event) => { if (pane.handleKey(event)) event.accepted = true }
                onActiveFocusChanged: if (activeFocus) pane.forceActiveFocus()
                onTextChanged: if (findBar.visible) recount.restart()

                FontMetrics { id: fm; font: edit.font }

                TapHandler {
                    acceptedButtons: Qt.RightButton
                    onTapped: (point) => contextMenu.popup(edit, point.position.x, point.position.y)
                }
            }
        }

        Rectangle {
            anchors.fill: parent
            visible: pane.dimmed
            color: appTheme.background
            opacity: 0.25
        }
    }

    Menu {
        id: contextMenu
        MenuItem { text: qsTr("Send Selection to Agent…"); onTriggered: selectionPrompt.show() }
        MenuSeparator { }
        MenuItem { text: qsTr("Cut"); enabled: !doc.readOnly && edit.selectedText.length > 0; onTriggered: edit.cut() }
        MenuItem { text: qsTr("Copy"); enabled: edit.selectedText.length > 0; onTriggered: edit.copy() }
        MenuItem { text: qsTr("Paste"); enabled: !doc.readOnly && edit.canPaste; onTriggered: edit.paste() }
        MenuItem { text: qsTr("Select All"); onTriggered: edit.selectAll() }
        MenuSeparator { }
        MenuItem {
            text: qsTr("Toggle Comment")
            enabled: !doc.readOnly
            onTriggered: pane.applySelection(doc.toggleComment(pane.selectionStart(), pane.selectionEnd()))
        }
        MenuItem { text: qsTr("Format Document"); enabled: !doc.readOnly && doc.canFormat && !doc.formatting; onTriggered: pane.formatDocument() }
        MenuItem { text: qsTr("Save"); enabled: !doc.readOnly && doc.modified; onTriggered: pane.save(false, false) }
    }

    // An image file: the picture, at its own size or smaller to fit the pane,
    // centered, with its type, size and bytes below (as in Changes). Scrolls
    // when the pane is shorter than picture and caption.
    Flickable {
        id: imageView
        anchors.top: recoveryBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        visible: doc.isImage && doc.loadError.length === 0
        clip: true
        contentWidth: width
        contentHeight: Math.max(height, imageColumn.implicitHeight + 48)
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {}

        readonly property real fit: Math.min(1, Math.max(1, width - 48) / Math.max(1, doc.imageWidth),
                                             Math.max(1, height - 80) / Math.max(1, doc.imageHeight))

        Column {
            id: imageColumn
            anchors.horizontalCenter: parent.horizontalCenter
            y: Math.max(24, (imageView.height - implicitHeight) / 2)
            spacing: 10
            Image {
                id: picture
                anchors.horizontalCenter: parent.horizontalCenter
                width: Math.max(1, Math.round(doc.imageWidth * imageView.fit))
                height: Math.max(1, Math.round(doc.imageHeight * imageView.fit))
                source: doc.isImage ? doc.imageUrl : ""
                // Decoded at the screen's pixels, not the layout's, so it
                // stays sharp at fractional scale.
                sourceSize.width: width * Screen.devicePixelRatio
                sourceSize.height: height * Screen.devicePixelRatio
                asynchronous: true
                cache: false
                fillMode: Image.PreserveAspectFit
                smooth: true
                mipmap: true
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: picture.status === Image.Error ? qsTr("Couldn't show this image.") : doc.imageCaption
                color: appTheme.overlay0
                font.pixelSize: 11
                font.features: { "tnum": 1 }
            }
        }
    }

    // A file that couldn't be opened.
    Text {
        anchors.centerIn: parent
        width: Math.min(parent.width - 40, 460)
        visible: doc.loadError.length > 0
        text: doc.loadError
        color: appTheme.subtext0
        font.pixelSize: 13
        wrapMode: Text.WordWrap
        horizontalAlignment: Text.AlignHCenter
    }

    // --- find and replace ---------------------------------------------------------------------
    component FindControl: Label {
        id: fc
        property string tip
        signal clicked()
        width: Math.max(26, Math.ceil(implicitWidth))
        height: 32
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        color: appTheme.foreground
        opacity: fcHover.hovered ? 1 : 0.65
        font.pixelSize: 14
        HoverHandler { id: fcHover; cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: fc.clicked() }
        ToolTip.visible: fcHover.hovered
        ToolTip.text: tip
        ToolTip.delay: 600
    }

    Rectangle {
        id: findBar
        objectName: "editorFindBar"
        visible: false
        anchors.top: recoveryBar.bottom
        anchors.right: parent.right
        anchors.margins: 8
        width: contentWidth + 16
        height: findRows.height + 8
        radius: Math.min(6, appTheme.radius)
        color: appTheme.surface
        border.color: Qt.rgba(appTheme.foreground.r, appTheme.foreground.g, appTheme.foreground.b, 0.12)
        z: 5
        property int total: 0
        // How many Replace all replaced, until either field changes; else -1.
        property int replaced: -1
        property bool replaceShown: false
        // Aa: kept while the pane is, and applied while the bar is open.
        property bool matchCase: false
        readonly property bool canReplace: !doc.readOnly && !pane.readMode
        readonly property bool hasMatch: findField.text.length > 0 && total > 0

        // The fields give way in a narrow pane; in a narrower one they have a
        // line to themselves and the controls go under them.
        readonly property real room: Math.max(0, pane.width - 32)
        readonly property real beside: Math.max(
            caseControl.width + 4 + (countLabel.visible ? countLabel.width + 4 : 0) + (replaceToggle.visible ? replaceToggle.width + 4 : 0)
                + nextControl.width + previousControl.width + closeControl.width + 12,
            replaceShown ? replaceButton.width + replaceAllButton.width + 8 : 0)
        readonly property bool stacked: room < beside + 80
        readonly property real fieldWidth: stacked ? room : Math.min(220, room - beside)
        readonly property real contentWidth: stacked ? room : fieldWidth + beside

        onCanReplaceChanged: if (!canReplace) showReplace(false)

        function open() {
            if (!visible) {
                replaceShown = false
                replaced = -1
            }
            visible = true
            doc.searchCaseSensitive = matchCase
            if (edit.selectedText.length > 0 && edit.selectedText.indexOf(" ") < 0) findField.text = edit.selectedText
            findField.forceActiveFocus()
            findField.selectAll()
            update()
        }
        function close() {
            visible = false
            highlightTimer.stop()
            doc.searchTerm = ""
            // Search results opened later match any case.
            doc.searchCaseSensitive = false
            edit.forceActiveFocus()
        }
        // The highlighting waits for a pause in typing; the count doesn't.
        function update() {
            highlightTimer.restart()
            count()
        }
        function toggleCase() {
            matchCase = !matchCase
            replaced = -1
            doc.searchCaseSensitive = matchCase
            count()
        }
        function count() { total = doc.countOf(findField.text) }
        function step(backward) {
            const from = backward ? pane.selectionStart() : pane.selectionEnd()
            show(doc.find(findField.text, from, backward))
        }
        function show(hit) {
            if (hit.start === undefined) return
            edit.select(hit.start, hit.end)
            const r = edit.positionToRectangle(hit.start)
            if (r.y < flick.contentY || r.y + r.height > flick.contentY + flick.height)
                flick.contentY = Math.max(0, Math.min(flick.contentHeight - flick.height, r.y - flick.height / 3))
        }
        function showReplace(on) {
            if (on) {
                replaceShown = true
                replaceField.forceActiveFocus()
            } else {
                if (replaceField.activeFocus) findField.forceActiveFocus()
                replaceShown = false
            }
        }
        function replaceOne() {
            if (!canReplace || !hasMatch) return
            show(doc.replaceMatch(findField.text, replaceField.text, pane.selectionStart(), pane.selectionEnd()))
            count()
        }
        function replaceAll() {
            if (!canReplace || !hasMatch) return
            // The line at the top stays there: the edit moves the caret, which
            // scrolls to it, and can wrap the lines above differently.
            const x = flick.contentX
            const line = doc.lineColumn(edit.positionAt(0, flick.contentY)).line
            const below = flick.contentY - edit.positionToRectangle(doc.positionOf(line)).y
            const n = doc.replaceAllMatches(findField.text, replaceField.text)
            count()
            if (n === 0) return
            replaced = n
            const y = edit.positionToRectangle(doc.positionOf(line)).y + below
            flick.contentY = Math.max(0, Math.min(flick.contentHeight - flick.height, y))
            flick.contentX = Math.max(0, Math.min(flick.contentWidth - flick.width, x))
        }
        // The keys both fields share.
        function handleKey(event, other) {
            const plain = !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier))
            if (event.key === Qt.Key_Escape) {
                close()
            } else if (replaceShown && plain && (event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab)) {
                other.forceActiveFocus()
                other.selectAll()
            } else if (replaced >= 0 && canReplace && event.matches(StandardKey.Undo)) {
                // Right after Replace all, undo means that, not the field's text.
                replaced = -1
                edit.undo()
                count()
            } else {
                return
            }
            event.accepted = true
        }

        // Clicks stay here: in the text behind they'd move the selection.
        MouseArea { anchors.fill: parent }

        Timer { id: highlightTimer; interval: 70; onTriggered: doc.searchTerm = findField.text }

        // The text changed under the bar: typing, undo, a reload.
        Timer { id: recount; interval: 100; onTriggered: if (findBar.visible) findBar.count() }

        Column {
            id: findRows
            x: 8
            y: 4
            width: findBar.contentWidth
            spacing: 8  // room for the second field's floating label

            Flow {
                width: parent.width
                spacing: 4
                TextField {
                    id: findField
                    objectName: "findField"
                    width: findBar.fieldWidth
                    height: 32
                    topPadding: 4
                    bottomPadding: 4
                    font.pixelSize: 13
                    placeholderText: qsTr("Find in file")
                    onTextChanged: findBar.replaced = -1
                    onTextEdited: { findBar.update(); if (text.length > 0) findBar.step(false) }
                    Keys.onPressed: (event) => {
                        if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                            if (text.length > 0) findBar.step(event.modifiers & Qt.ShiftModifier)
                            event.accepted = true
                        } else {
                            findBar.handleKey(event, replaceField)
                        }
                    }
                }
                FindControl {
                    id: caseControl
                    objectName: "findCase"
                    text: "Aa"
                    font.pixelSize: 12
                    color: findBar.matchCase ? appTheme.accent : appTheme.foreground
                    opacity: findBar.matchCase ? 1 : 0.65
                    background: Rectangle {
                        visible: findBar.matchCase
                        anchors.fill: parent
                        anchors.topMargin: 4
                        anchors.bottomMargin: 4
                        radius: Math.min(4, appTheme.radius)
                        color: Qt.alpha(Qt.color(appTheme.accent), 0.18)
                        border.color: appTheme.accent
                    }
                    tip: qsTr("Match case")
                    onClicked: findBar.toggleCase()
                }
                Label {
                    id: countLabel
                    objectName: "findCount"
                    width: Math.ceil(implicitWidth)
                    height: 32
                    verticalAlignment: Text.AlignVCenter
                    leftPadding: 6
                    rightPadding: 6
                    visible: findField.text.length > 0
                    text: findBar.replaced >= 0 ? qsTr("Replaced %1").arg(findBar.replaced)
                          : findBar.total === 0 ? qsTr("No matches")
                          : findBar.total === 1 ? qsTr("1 match") : qsTr("%1 matches").arg(findBar.total)
                    color: appTheme.foreground
                    opacity: 0.7
                    font.pixelSize: 12
                }
                FindControl {
                    id: replaceToggle
                    objectName: "replaceToggle"
                    visible: findBar.canReplace
                    text: qsTr("Replace")
                    font.pixelSize: 12
                    leftPadding: 6
                    rightPadding: 6
                    tip: findBar.replaceShown ? qsTr("Hide replace") : qsTr("Show replace")
                    onClicked: findBar.showReplace(!findBar.replaceShown)
                }
                FindControl {
                    id: nextControl
                    text: "↓"
                    tip: qsTr("Next (Enter)")
                    onClicked: if (findField.text.length > 0) findBar.step(false)
                }
                FindControl {
                    id: previousControl
                    text: "↑"
                    tip: qsTr("Previous (Shift+Enter)")
                    onClicked: if (findField.text.length > 0) findBar.step(true)
                }
                FindControl {
                    id: closeControl
                    objectName: "findClose"
                    text: "×"
                    tip: qsTr("Close (Esc)")
                    onClicked: findBar.close()
                }
            }

            Flow {
                width: parent.width
                spacing: 4
                visible: findBar.replaceShown
                TextField {
                    id: replaceField
                    objectName: "replaceField"
                    width: findBar.fieldWidth
                    height: 32
                    topPadding: 4
                    bottomPadding: 4
                    font.pixelSize: 13
                    placeholderText: qsTr("Replace with")
                    onTextChanged: findBar.replaced = -1
                    Keys.onPressed: (event) => {
                        if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                            findBar.replaceOne()
                            event.accepted = true
                        } else {
                            findBar.handleKey(event, findField)
                        }
                    }
                }
                BarButton {
                    id: replaceButton
                    objectName: "replaceButton"
                    width: Math.ceil(implicitWidth)
                    height: 32
                    enabled: findBar.hasMatch
                    label: qsTr("Replace")
                    onClicked: findBar.replaceOne()
                }
                BarButton {
                    id: replaceAllButton
                    objectName: "replaceAllButton"
                    width: Math.ceil(implicitWidth)
                    height: 32
                    enabled: findBar.hasMatch
                    label: qsTr("Replace all")
                    onClicked: findBar.replaceAll()
                }
            }
        }
    }

    // --- Markdown read mode ----------------------------------------------------------------
    Flickable {
        id: readerFlick
        anchors.top: recoveryBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        visible: pane.readMode
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        contentWidth: width
        contentHeight: reader.implicitHeight + 64
        ScrollBar.vertical: ScrollBar { }

        // Code blocks and front matter: full-width fills under the text.
        Repeater {
            model: reader.fills
            delegate: Rectangle {
                required property var modelData
                x: reader.x - 12
                y: reader.y + modelData.y - 6
                width: reader.width + 24
                height: modelData.height + 12
                radius: Math.min(6, appTheme.radius)
                color: appTheme.surface0
            }
        }

        TextEdit {
            id: reader
            // A reading column: past 760 the margins grow instead.
            width: Math.min(760, readerFlick.width - 56)
            x: Math.max(28, (readerFlick.width - width) / 2)
            y: 32
            readOnly: true
            selectByMouse: true
            persistentSelection: true
            textFormat: TextEdit.RichText
            wrapMode: TextEdit.Wrap
            color: appTheme.foreground
            selectionColor: pane.selection
            selectedTextColor: appTheme.foreground
            font.pointSize: pane.textSize + 2
            onLinkActivated: (link) => pane.followLink(link)
            property var fills: []
            // Measured once the layout has settled after a render or resize.
            function updateFills() { fillTimer.restart() }
            Timer { id: fillTimer; interval: 60; onTriggered: reader.fills = doc.readerFills(reader.textDocument) }
            onContentHeightChanged: updateFills()
            onWidthChanged: updateFills()
            Keys.onPressed: (event) => {
                const ctrl = event.modifiers & Qt.ControlModifier, shift = event.modifiers & Qt.ShiftModifier
                if (ctrl && shift && event.key === Qt.Key_M) { pane.toggleReadMode(); event.accepted = true }
                else if (event.key === Qt.Key_PageDown || event.key === Qt.Key_Space) {
                    readerFlick.contentY = Math.min(readerFlick.contentHeight - readerFlick.height, readerFlick.contentY + readerFlick.height * 0.9)
                    event.accepted = true
                } else if (event.key === Qt.Key_PageUp) {
                    readerFlick.contentY = Math.max(0, readerFlick.contentY - readerFlick.height * 0.9)
                    event.accepted = true
                }
            }
            HoverHandler { cursorShape: reader.hoveredLink.length > 0 ? Qt.PointingHandCursor : Qt.IBeamCursor }
        }
    }

    // --- Send Selection to Agent ----------------------------------------------------------
    Popup {
        id: selectionPrompt
        property var prepared: ({})
        property var mode: ({ kind: "copy", label: qsTr("Copy"), agents: [] })
        property int selStart: 0
        property int selEnd: 0
        x: Math.max(8, Math.min(pane.width - width - 8, gutter.width + 24))
        width: Math.min(420, pane.width - 16)
        padding: 10
        modal: false
        focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        Material.roundedScale: appTheme.radius
        background: Rectangle {
            color: appTheme.mantle
            border.color: appTheme.accent
            radius: Math.min(6, appTheme.radius)
        }

        function show() {
            if (pane.readMode || doc.path.length === 0) return
            selStart = pane.selectionStart()
            selEnd = pane.selectionEnd()
            prepared = doc.prepareSelection(selStart, selEnd)
            mode = doc.sendMode(prepared.root || "")
            instruction.text = ""
            // Below the selection when it is on screen, else near the top.
            const r = edit.positionToRectangle(selEnd)
            const below = edit.mapToItem(pane, 0, r.y + r.height).y
            y = below > body.y && below < pane.height - 140 ? below + 4 : body.y + 8
            open()
            instruction.forceActiveFocus()
        }
        // The agents are asked again; a single agent or the clipboard is used
        // only if it is what the button showed, else the button catches up.
        function primary() {
            if (instruction.text.trim().length === 0) return
            const now = doc.sendMode(prepared.root || "")
            const changed = JSON.stringify(now) !== JSON.stringify(mode)
            mode = now
            if (now.kind === "choose") { agentMenu.popup(primaryButton, 0, primaryButton.height + 4); return }
            if (changed) return
            deliver(now.kind === "send" ? now.agents[0].id : "")
        }
        function deliver(agentId) {
            if (doc.deliverSelection(agentId, instruction.text, prepared)) close()
            else mode = doc.sendMode(prepared.root || "")
        }
        onClosed: {
            if (selStart === selEnd) edit.cursorPosition = selStart
            else edit.select(selStart, selEnd)
            edit.forceActiveFocus()
        }

        contentItem: Column {
            spacing: 8
            Text {
                width: parent.width
                text: selectionPrompt.prepared.reference || ""
                color: appTheme.overlay0
                font.family: pane.mono
                font.pixelSize: 11
                elide: Text.ElideMiddle
            }
            TextField {
                id: instruction
                width: parent.width
                placeholderText: qsTr("Instruction for the agent")
                font.pixelSize: 13
                Keys.onPressed: (event) => {
                    if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                        selectionPrompt.primary()
                        event.accepted = true
                    }
                }
            }
            Row {
                anchors.right: parent.right
                spacing: 8
                BarButton { label: qsTr("Cancel"); onClicked: selectionPrompt.close() }
                BarButton {
                    id: primaryButton
                    label: selectionPrompt.mode.label
                    enabled: instruction.text.trim().length > 0
                    onClicked: selectionPrompt.primary()
                }
            }
        }

        Menu {
            id: agentMenu
            Repeater {
                model: selectionPrompt.mode.agents
                delegate: MenuItem {
                    required property var modelData
                    text: modelData.label
                    onTriggered: selectionPrompt.deliver(modelData.id)
                }
            }
        }
    }

    ThemedDialog {
        id: askDialog
        property string text: ""
        property string okText: ""
        property var action: null
        // Asking about a save, which waits for the answer.
        property bool aboutSave: false
        // What was agreed to, done once the dialog has closed and given the
        // keys back: it may close the pane, or open the next file's question.
        property var agreed: null
        function dropSaveQuestion() {
            if (!aboutSave) return
            aboutSave = false
            pane.saveSettled(false)
        }
        function runAgreed() {
            const run = agreed
            agreed = null
            if (run) Qt.callLater(run)
        }
        anchors.centerIn: parent
        parent: Overlay.overlay
        modal: true
        // The keys too: Enter must not reach the text behind it.
        focus: true
        Material.roundedScale: appTheme.radius
        implicitWidth: Math.min(460, (parent ? parent.width : 500) - 80)
        standardButtons: okText.length > 0 ? Dialog.Ok | Dialog.Cancel : Dialog.Ok
        onOpened: if (okText.length > 0 && standardButton(Dialog.Ok)) standardButton(Dialog.Ok).text = okText
        Label {
            text: askDialog.text
            wrapMode: Text.WordWrap
            width: askDialog.availableWidth
        }
        onAccepted: {
            aboutSave = false
            if (action) agreed = action
            if (!visible) runAgreed()
        }
        onRejected: dropSaveQuestion()
        onClosed: {
            // Back to whichever is showing: the editor is hidden in read mode.
            if (pane.readMode) reader.forceActiveFocus()
            else edit.forceActiveFocus()
            runAgreed()
        }
    }
}
