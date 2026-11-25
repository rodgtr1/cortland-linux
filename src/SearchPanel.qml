import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// The Search panel: a fixed-string search of the focused pane's project.
// One row per file with its first match; a click opens it in the editor at
// that line. The status line says when a search was cut short.
Item {
    id: panel
    signal openFile(string path, int line)

    function focusField() {
        field.forceActiveFocus()
        field.selectAll()
    }
    function escaped(s) { return s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;") }

    TextField {
        id: field
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: 8
        // A compact box, not Material's tall floating-label field.
        height: Math.round(30 * config.sidebarTextScale)
        leftPadding: 28
        rightPadding: 8
        topPadding: 0
        bottomPadding: 0
        verticalAlignment: TextInput.AlignVCenter
        font.pixelSize: Math.round(13 * config.sidebarTextScale)
        color: appTheme.foreground
        selectionColor: Qt.alpha(appTheme.accent, 0.4)
        selectedTextColor: appTheme.foreground
        background: Rectangle {
            radius: Math.min(5, appTheme.radius)
            color: appTheme.background
            border.color: field.activeFocus ? appTheme.accent : appTheme.surface0
            Image {
                x: 8
                anchors.verticalCenter: parent.verticalCenter
                width: 14
                height: 14
                sourceSize: Qt.size(28, 28)
                source: "data:image/svg+xml;utf8," + encodeURIComponent(
                    '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="' + appTheme.overlay0
                    + '" stroke-width="2" stroke-linecap="round"><circle cx="11" cy="11" r="6.5"/><path d="M20 20l-4.2-4.2"/></svg>')
            }
            Text {
                x: field.leftPadding
                anchors.verticalCenter: parent.verticalCenter
                visible: field.text.length === 0
                text: qsTr("Search files…")
                color: appTheme.overlay0
                font.pixelSize: Math.round(13 * config.sidebarTextScale)
            }
        }
        text: searchModel.query
        onTextEdited: searchModel.query = text
        Keys.onReturnPressed: searchModel.searchNow()
        Keys.onEnterPressed: searchModel.searchNow()
        Keys.onDownPressed: if (results.count > 0) { results.currentIndex = 0; results.forceActiveFocus() }
        Keys.onEscapePressed: { searchModel.query = ""; text = "" }
    }

    Text {
        id: status
        anchors.top: field.bottom
        anchors.topMargin: 6
        anchors.left: parent.left
        anchors.leftMargin: 12
        anchors.right: parent.right
        anchors.rightMargin: 12
        text: searchModel.status
        color: appTheme.overlay0
        font.pixelSize: Math.round(11 * config.sidebarTextScale)
        elide: Text.ElideRight
    }

    ListView {
        id: results
        anchors.top: status.bottom
        anchors.topMargin: 6
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        clip: true
        model: searchModel
        currentIndex: -1
        boundsBehavior: Flickable.StopAtBounds
        highlightFollowsCurrentItem: false
        ScrollBar.vertical: ScrollBar {}

        delegate: Rectangle {
            id: result
            required property int index
            required property string path
            required property string fileName
            required property string relativePath
            required property int line
            required property string text
            required property int matchStart
            required property int matchLength
            required property int matchCount

            width: ListView.view.width
            height: Math.round(58 * config.sidebarTextScale)
            color: ListView.isCurrentItem && results.activeFocus ? Qt.alpha(appTheme.accent, 0.28)
                   : hover.hovered ? Qt.lighter(appTheme.mantle, 1.25) : "transparent"
            HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
            TapHandler {
                onTapped: {
                    results.currentIndex = result.index
                    panel.openFile(result.path, result.line)
                }
            }
            TapHandler {
                acceptedButtons: Qt.RightButton
                onTapped: (point) => {
                    results.currentIndex = result.index
                    menu.path = result.path
                    menu.line = result.line
                    menu.popup(result, point.position.x, point.position.y)
                }
            }
            ToolTip.visible: hover.hovered
            ToolTip.delay: 800
            ToolTip.text: result.path + ":" + result.line

            Text {
                id: name
                x: 12
                y: 6
                width: parent.width - 24 - countText.width
                text: result.fileName
                color: appTheme.foreground
                font.pixelSize: Math.round(12 * config.sidebarTextScale)
                font.weight: Font.Medium
                elide: Text.ElideRight
            }
            Text {
                id: countText
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.baseline: name.baseline
                text: result.matchCount
                color: appTheme.overlay0
                font.pixelSize: Math.round(10 * config.sidebarTextScale)
            }
            Text {
                id: where
                x: 12
                anchors.top: name.bottom
                anchors.topMargin: 1
                width: parent.width - 24
                text: result.relativePath + ":" + result.line
                color: appTheme.overlay0
                font.pixelSize: Math.round(10 * config.sidebarTextScale)
                elide: Text.ElideMiddle
            }
            Text {
                x: 12
                anchors.top: where.bottom
                anchors.topMargin: 3
                width: parent.width - 24
                textFormat: Text.StyledText
                elide: Text.ElideRight
                font.family: config.fontFamily
                font.pixelSize: Math.round(11 * config.sidebarTextScale)
                color: appTheme.subtext0
                // The match in the accent color, the rest muted.
                text: {
                    const t = result.text, s = result.matchStart, n = result.matchLength
                    if (n <= 0) return panel.escaped(t)
                    return panel.escaped(t.substring(0, s))
                        + "<font color='" + appTheme.accent + "'><b>" + panel.escaped(t.substring(s, s + n)) + "</b></font>"
                        + panel.escaped(t.substring(s + n))
                }
            }
        }

        Keys.onUpPressed: {
            if (currentIndex <= 0) { currentIndex = -1; field.forceActiveFocus() }
            else currentIndex = currentIndex - 1
        }
        Keys.onDownPressed: currentIndex = Math.min(count - 1, currentIndex + 1)
        Keys.onReturnPressed: if (currentItem) panel.openFile(currentItem.path, currentItem.line)
        Keys.onEnterPressed: if (currentItem) panel.openFile(currentItem.path, currentItem.line)
    }

    Menu {
        id: menu
        property string path
        property int line
        Material.roundedScale: appTheme.radius
        MenuItem { text: qsTr("Open in Editor"); onTriggered: panel.openFile(menu.path, menu.line) }
        MenuItem { text: qsTr("Copy Path"); onTriggered: desktop.copyText(menu.path) }
        MenuItem { text: qsTr("Show in File Manager"); onTriggered: desktop.showInFileManager(menu.path) }
    }
}
