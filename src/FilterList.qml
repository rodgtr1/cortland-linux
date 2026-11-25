import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// The shared body of quick open and the command palette, as in the Mac
// app's FilterableListPanel: a search field over a list. Typing filters,
// Up and Down move the selection, Enter acts, Escape closes. Each row is a
// title, an optional subtitle, and an optional icon.
Popup {
    id: popup
    property alias placeholder: placeholderText.text
    property alias model: list.model
    // A row's fields, read from the model by these roles.
    property string titleRole: "title"
    property string subtitleRole: "subtitle"
    property string iconRole: ""
    // Subtitles next to the title (the palette's shortcuts) or below it
    // (quick open's paths).
    property bool subtitleBelow: false
    property string emptyText: ""
    property alias query: field.text
    signal activated(int index)

    parent: Overlay.overlay
    x: Math.round((parent.width - width) / 2)
    y: Math.round(parent.height * 0.12)
    width: Math.min(620, parent.width - 80)
    height: Math.min(440, parent.height - y - 40)
    modal: true
    dim: false
    focus: true
    padding: 0
    Material.roundedScale: appTheme.radius

    background: Rectangle {
        color: appTheme.mantle
        radius: Math.min(10, appTheme.radius)
        border.color: appTheme.surface0
    }

    onOpened: { field.forceActiveFocus(); list.currentIndex = list.count > 0 ? 0 : -1 }

    function activateCurrent() {
        if (list.currentIndex < 0 || list.currentIndex >= list.count) return
        const i = list.currentIndex
        close()
        activated(i)
    }
    function svg(body, color) {
        return "data:image/svg+xml;utf8," + encodeURIComponent(
            '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="' + color
            + '" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round">' + body + '</svg>')
    }

    Connections {
        target: list
        // A new result set selects its first row.
        function onCountChanged() { list.currentIndex = list.count > 0 ? 0 : -1 }
    }

    TextField {
        id: field
        x: 14
        y: 14
        width: parent.width - 28
        height: 38
        leftPadding: 36
        topPadding: 0
        bottomPadding: 0
        verticalAlignment: TextInput.AlignVCenter
        font.pixelSize: 15
        color: appTheme.foreground
        selectionColor: Qt.alpha(appTheme.accent, 0.4)
        selectedTextColor: appTheme.foreground
        background: Rectangle {
            radius: Math.min(6, appTheme.radius)
            color: appTheme.background
            border.color: field.activeFocus ? appTheme.accent : appTheme.surface0
            Image {
                x: 11
                anchors.verticalCenter: parent.verticalCenter
                width: 16
                height: 16
                sourceSize: Qt.size(32, 32)
                source: popup.svg('<circle cx="11" cy="11" r="6.5"/><path d="M20 20l-4.2-4.2"/>', appTheme.overlay0)
            }
            Text {
                id: placeholderText
                x: field.leftPadding
                anchors.verticalCenter: parent.verticalCenter
                visible: field.text.length === 0
                color: appTheme.overlay0
                font.pixelSize: 15
            }
        }
        Keys.onPressed: (event) => {
            switch (event.key) {
            case Qt.Key_Down:
                list.currentIndex = Math.min(list.count - 1, list.currentIndex + 1); break
            case Qt.Key_Up:
                list.currentIndex = Math.max(0, list.currentIndex - 1); break
            case Qt.Key_PageDown:
                list.currentIndex = Math.min(list.count - 1, list.currentIndex + 8); break
            case Qt.Key_PageUp:
                list.currentIndex = Math.max(0, list.currentIndex - 8); break
            case Qt.Key_Return:
            case Qt.Key_Enter:
                popup.activateCurrent(); break
            case Qt.Key_Escape:
                popup.close(); break
            default:
                return
            }
            event.accepted = true
        }
    }

    ListView {
        id: list
        anchors.top: field.bottom
        anchors.topMargin: 10
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 8
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        highlightMoveDuration: 0
        ScrollBar.vertical: ScrollBar {}
        onCurrentIndexChanged: positionViewAtIndex(currentIndex, ListView.Contain)

        delegate: Rectangle {
            id: row
            required property int index
            required property var model
            readonly property string title: model[popup.titleRole] || ""
            readonly property string subtitle: model[popup.subtitleRole] || ""
            readonly property string icon: popup.iconRole.length > 0 ? (model[popup.iconRole] || "") : ""
            readonly property bool current: ListView.isCurrentItem
            width: ListView.view.width
            height: popup.subtitleBelow ? 44 : 34
            radius: Math.min(6, appTheme.radius)
            color: current ? Qt.alpha(appTheme.accent, 0.22) : rowHover.hovered ? appTheme.surface0 : "transparent"
            HoverHandler { id: rowHover }
            TapHandler {
                onTapped: { list.currentIndex = row.index; popup.activateCurrent() }
            }

            Image {
                id: rowIcon
                visible: row.icon.length > 0
                x: 10
                anchors.verticalCenter: parent.verticalCenter
                width: visible ? 18 : 0
                height: 18
                sourceSize: Qt.size(36, 36)
                source: visible ? popup.svg(row.icon, row.current ? appTheme.accent : appTheme.subtext0) : ""
            }
            Text {
                id: titleText
                x: rowIcon.visible ? 38 : 12
                y: popup.subtitleBelow ? 5 : (parent.height - height) / 2
                width: popup.subtitleBelow ? parent.width - x - 12
                       : Math.min(implicitWidth, parent.width - x - 12 - (sideSubtitle.visible ? sideSubtitle.implicitWidth + 16 : 0))
                text: row.title
                color: appTheme.foreground
                font.pixelSize: 14
                font.weight: Font.Medium
                elide: Text.ElideRight
            }
            Text {
                visible: popup.subtitleBelow && row.subtitle.length > 0
                x: titleText.x
                anchors.top: titleText.bottom
                anchors.topMargin: 1
                width: parent.width - x - 12
                text: row.subtitle
                color: appTheme.overlay0
                font.pixelSize: 11
                elide: Text.ElideMiddle
            }
            Text {
                id: sideSubtitle
                visible: !popup.subtitleBelow && row.subtitle.length > 0
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                text: row.subtitle
                color: appTheme.overlay0
                font.pixelSize: 12
            }
        }

        Text {
            anchors.centerIn: parent
            visible: list.count === 0 && popup.emptyText.length > 0
            text: popup.emptyText
            color: appTheme.overlay0
            font.pixelSize: 13
        }
    }
}
