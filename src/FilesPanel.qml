import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// The Files panel: the focused pane's project as a tree. Folders open with a
// click; a file opens in the editor with a double-click or Enter. Hidden and
// gitignored entries show dimmed when hidden files are on (Ctrl+Shift+.).
Item {
    id: panel
    property string directory: ""
    property bool shown: false
    signal openFile(string path)
    signal openTerminal(string directory)

    property string selectedPath: ""

    onDirectoryChanged: fileTree.setDirectory(directory)
    onShownChanged: fileTree.panelVisible = shown
    Component.onCompleted: { fileTree.setDirectory(directory); fileTree.panelVisible = shown }

    function focusTree() { list.forceActiveFocus() }

    function svg(body, color, width) {
        return "data:image/svg+xml;utf8," + encodeURIComponent(
            '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="' + color
            + '" stroke-width="' + (width || 1.8) + '" stroke-linecap="round" stroke-linejoin="round">' + body + '</svg>')
    }
    readonly property string folderIcon: '<path d="M3 7a2 2 0 0 1 2-2h4l2 2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z"/>'
    readonly property string folderOpenIcon: '<path d="M3 7a2 2 0 0 1 2-2h4l2 2h7a2 2 0 0 1 2 2v1"/><path d="M3 7v10a2 2 0 0 0 2 2h12.5a2 2 0 0 0 1.9-1.4l1.8-5.6a1 1 0 0 0-1-1.3H7.4a2 2 0 0 0-1.9 1.4L3 19"/>'
    readonly property string fileIcon: '<path d="M14 3H7a2 2 0 0 0-2 2v14a2 2 0 0 0 2 2h10a2 2 0 0 0 2-2V8z"/><path d="M14 3v5h5"/>'

    function select(row) {
        if (row < 0 || row >= list.count) return
        list.currentIndex = row
        list.positionViewAtIndex(row, ListView.Contain)
        const item = list.itemAtIndex(row)
        panel.selectedPath = item ? item.path : ""
    }
    function activate(row, isDirectory, path) {
        if (isDirectory) fileTree.toggle(row)
        else panel.openFile(path)
    }
    function setHidden(show) { config.setBool("editor", "show_hidden_files", show) }
    function toggleHidden() { setHidden(!fileTree.showHidden) }

    // The selection is kept by path, so rows coming and going above it
    // don't move it to another file.
    Connections {
        target: fileTree
        function onCountChanged() { panel.restoreSelection() }
        function onRootChanged() { panel.selectedPath = ""; list.currentIndex = -1 }
        function onRevealed(row) { panel.select(row) }
    }
    function restoreSelection() {
        if (selectedPath.length === 0) return
        const row = fileTree.rowOf(selectedPath)
        list.currentIndex = row
        if (row < 0) selectedPath = ""
    }

    component IconButton: Item {
        id: ib
        property string body
        property string tip
        property bool on: false
        property bool spinning: false
        signal clicked()
        width: 24
        height: 24
        Image {
            id: ibImage
            anchors.centerIn: parent
            width: 16
            height: 16
            sourceSize: Qt.size(32, 32)
            source: panel.svg(ib.body, ib.on || ibHover.hovered ? appTheme.foreground : appTheme.overlay0, 2)
            RotationAnimation on rotation {
                running: ib.spinning
                from: 0; to: 360; duration: 900; loops: Animation.Infinite
                onRunningChanged: if (!running) ibImage.rotation = 0
            }
        }
        HoverHandler { id: ibHover; cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: ib.clicked() }
        ToolTip.visible: ibHover.hovered
        ToolTip.delay: 600
        ToolTip.text: ib.tip
    }

    // --- the project's name, and the tree's buttons --------------------------------------
    Rectangle {
        id: bar
        width: parent.width
        height: Math.round(30 * config.sidebarTextScale)
        color: "transparent"
        Text {
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.right: buttons.left
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            text: fileTree.rootName.length > 0 ? fileTree.rootName : qsTr("No folder")
            color: fileTree.rootName.length > 0 ? appTheme.foreground : appTheme.overlay0
            font.pixelSize: Math.round(12 * config.sidebarTextScale)
            font.weight: Font.DemiBold
            elide: Text.ElideMiddle
            HoverHandler { id: rootHover }
            ToolTip.visible: rootHover.hovered && fileTree.root.length > 0
            ToolTip.delay: 600
            ToolTip.text: fileTree.root
        }
        Row {
            id: buttons
            anchors.right: parent.right
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            visible: fileTree.root.length > 0
            IconButton {
                tip: fileTree.showHidden ? qsTr("Hide Hidden Files (Ctrl+Shift+.)") : qsTr("Show Hidden Files (Ctrl+Shift+.)")
                on: fileTree.showHidden
                body: fileTree.showHidden
                      ? '<path d="M2 12s3.5-7 10-7 10 7 10 7-3.5 7-10 7S2 12 2 12z"/><circle cx="12" cy="12" r="3"/>'
                      : '<path d="M9.9 4.2A10 10 0 0 1 12 4c6.5 0 10 8 10 8a17 17 0 0 1-2.2 3.3M6.6 6.6A17 17 0 0 0 2 12s3.5 8 10 8a9.7 9.7 0 0 0 5.4-1.6"/><path d="M14.1 14.1a3 3 0 1 1-4.2-4.2"/><path d="M2 2l20 20"/>'
                onClicked: panel.toggleHidden()
            }
            IconButton {
                tip: qsTr("Collapse Folders")
                body: '<path d="M7 20l5-5 5 5"/><path d="M7 4l5 5 5-5"/>'
                onClicked: fileTree.collapseAll()
            }
            IconButton {
                tip: qsTr("Refresh")
                spinning: fileTree.loading
                body: '<path d="M20 11a8 8 0 1 0-2.3 5.7"/><path d="M20 4v7h-7"/>'
                onClicked: fileTree.refresh()
            }
        }
    }

    // --- the tree ----------------------------------------------------------------------
    ListView {
        id: list
        anchors.top: bar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        clip: true
        model: fileTree
        currentIndex: -1
        boundsBehavior: Flickable.StopAtBounds
        keyNavigationEnabled: false
        highlightFollowsCurrentItem: false
        activeFocusOnTab: true
        ScrollBar.vertical: ScrollBar {}

        delegate: Rectangle {
            id: row
            required property int index
            required property string path
            required property string name
            required property bool isDirectory
            required property bool hidden
            required property bool ignored
            required property int depth
            required property bool expanded
            readonly property bool selected: ListView.isCurrentItem
            readonly property color textColor: ignored ? appTheme.overlay0 : hidden ? appTheme.subtext0 : appTheme.foreground

            width: ListView.view.width
            height: Math.round(22 * config.sidebarTextScale)
            color: selected ? (list.activeFocus ? Qt.alpha(appTheme.accent, 0.28) : appTheme.surface0)
                   : rowHover.hovered ? Qt.lighter(appTheme.mantle, 1.25) : "transparent"

            HoverHandler { id: rowHover }
            TapHandler {
                acceptedButtons: Qt.LeftButton
                onTapped: {
                    list.forceActiveFocus()
                    panel.select(row.index)
                    if (row.isDirectory) fileTree.toggle(row.index)
                }
                onDoubleTapped: if (!row.isDirectory) panel.openFile(row.path)
            }
            TapHandler {
                acceptedButtons: Qt.RightButton
                onTapped: (point) => {
                    panel.select(row.index)
                    menu.target = { path: row.path, isDirectory: row.isDirectory }
                    menu.popup(row, point.position.x, point.position.y)
                }
            }

            Image {
                id: chevron
                x: 6 + row.depth * Math.round(14 * config.sidebarTextScale)
                anchors.verticalCenter: parent.verticalCenter
                width: Math.round(12 * config.sidebarTextScale)
                height: Math.round(12 * config.sidebarTextScale)
                visible: row.isDirectory
                sourceSize: Qt.size(24, 24)
                source: panel.svg('<path d="M9 6l6 6-6 6"/>', appTheme.overlay0, 2.4)
                rotation: row.expanded ? 90 : 0
            }
            Image {
                id: icon
                x: chevron.x + Math.round(15 * config.sidebarTextScale)
                anchors.verticalCenter: parent.verticalCenter
                width: Math.round(15 * config.sidebarTextScale)
                height: Math.round(15 * config.sidebarTextScale)
                sourceSize: Qt.size(30, 30)
                opacity: row.ignored ? 0.4 : row.hidden ? 0.55 : 1
                source: panel.svg(row.isDirectory ? (row.expanded ? panel.folderOpenIcon : panel.folderIcon) : panel.fileIcon,
                                  row.isDirectory ? appTheme.accent : appTheme.subtext0)
            }
            Text {
                anchors.left: icon.right
                anchors.leftMargin: 6
                anchors.right: parent.right
                anchors.rightMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                text: row.name
                color: row.textColor
                font.pixelSize: Math.round(13 * config.sidebarTextScale)
                elide: Text.ElideRight
            }
        }

        Keys.onPressed: (event) => {
            const row = currentIndex
            const item = row >= 0 ? itemAtIndex(row) : null
            switch (event.key) {
            case Qt.Key_Down:
                panel.select(Math.min(count - 1, row + 1)); break
            case Qt.Key_Up:
                panel.select(Math.max(0, row - 1)); break
            case Qt.Key_PageDown:
                panel.select(Math.min(count - 1, row + Math.max(1, Math.floor(height / 22) - 1))); break
            case Qt.Key_PageUp:
                panel.select(Math.max(0, row - Math.max(1, Math.floor(height / 22) - 1))); break
            case Qt.Key_Home:
                panel.select(0); break
            case Qt.Key_End:
                panel.select(count - 1); break
            case Qt.Key_Right:
                if (item && item.isDirectory) {
                    if (!item.expanded) fileTree.toggle(row)
                    else panel.select(row + 1)
                }
                break
            case Qt.Key_Left:
                if (item && item.isDirectory && item.expanded) fileTree.toggle(row)
                else panel.select(fileTree.parentRow(row))
                break
            case Qt.Key_Return:
            case Qt.Key_Enter:
                if (item) panel.activate(row, item.isDirectory, item.path)
                break
            default:
                return
            }
            event.accepted = true
        }

        // Right-click below the rows: Refresh and the hidden-files toggle.
        TapHandler {
            acceptedButtons: Qt.RightButton
            onTapped: (point) => {
                menu.target = null
                menu.popup(list, point.position.x, point.position.y)
            }
        }

        Text {
            anchors.centerIn: parent
            width: parent.width - 32
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            visible: list.count === 0 && !fileTree.loading
            text: fileTree.root.length === 0 ? qsTr("Focus a terminal to show its folder.") : qsTr("This folder is empty.")
            color: appTheme.overlay0
            font.pixelSize: Math.round(12 * config.sidebarTextScale)
        }
    }

    Menu {
        id: menu
        property var target: null
        readonly property string folder: target === null ? fileTree.root
                                         : target.isDirectory ? target.path
                                         : target.path.substring(0, target.path.lastIndexOf("/"))
        Material.roundedScale: appTheme.radius
        MenuItem {
            text: qsTr("Open in Editor")
            visible: menu.target !== null && !menu.target.isDirectory
            height: visible ? implicitHeight : 0
            onTriggered: panel.openFile(menu.target.path)
        }
        MenuItem {
            text: qsTr("Open Terminal Here")
            enabled: menu.folder.length > 0
            onTriggered: panel.openTerminal(menu.folder)
        }
        MenuItem {
            text: qsTr("Show in File Manager")
            enabled: menu.folder.length > 0
            onTriggered: desktop.showInFileManager(menu.target !== null ? menu.target.path : fileTree.root)
        }
        MenuSeparator { visible: menu.target !== null; height: visible ? implicitHeight : 0 }
        MenuItem {
            text: qsTr("Copy Path")
            visible: menu.target !== null
            height: visible ? implicitHeight : 0
            onTriggered: desktop.copyText(menu.target.path)
        }
        MenuItem {
            text: qsTr("Copy Relative Path")
            visible: menu.target !== null
            height: visible ? implicitHeight : 0
            onTriggered: desktop.copyText(fileTree.relativePath(menu.target.path))
        }
        MenuSeparator {}
        MenuItem {
            text: qsTr("Show Hidden Files")
            checkable: true
            checked: fileTree.showHidden
            onTriggered: panel.setHidden(checked)
        }
        MenuItem {
            text: qsTr("Refresh")
            onTriggered: fileTree.refresh()
        }
    }
}
