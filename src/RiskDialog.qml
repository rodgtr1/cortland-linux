import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// The risky changes an agent made (riskcenter.h), opened from its row in the
// Agents panel: what each is and where, Show change, and Ignore. It closes
// once none are left.
//
// Up/Down pick a warning, S or Enter shows its change, I opens its Ignore menu.
ThemedDialog {
    id: dialog
    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    padding: 0
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    implicitWidth: Math.min(600, (parent ? parent.width : 660) - 60)
    title: agentName.length > 0 ? qsTr("Risky changes by %1").arg(agentName) : qsTr("Risky changes")

    property string paneId: ""
    property string agentName: ""
    property string error: ""
    property bool saving: false
    readonly property var warnings: (riskCenter.revision, riskCenter.warnings(paneId))
    readonly property alias menu: ignoreMenu

    signal showChange(var warning)

    function show(pane, name) {
        paneId = pane
        agentName = name
        error = ""
        saving = false
        if (warnings.length === 0) return
        riskCenter.recheck(pane)
        list.currentIndex = 0
        open()
        list.forceActiveFocus()
    }
    function openIgnoreMenu(index) {
        const item = list.itemAtIndex(index)
        if (!item || saving) return
        list.currentIndex = index
        // The warning itself: the list may change while the menu is open.
        ignoreMenu.warning = warnings[index]
        ignoreMenu.popup(item.ignoreButton, 0, item.ignoreButton.height, ignoreMenu.itemAt(0))
    }
    onWarningsChanged: if (visible && warnings.length === 0) close()

    Connections {
        target: riskCenter
        function onIgnoreDone(paneId, error) {
            if (paneId !== dialog.paneId) return
            dialog.saving = false
            dialog.error = error.length > 0 ? qsTr("Couldn't ignore it: %1").arg(error) : ""
        }
    }

    Menu {
        id: ignoreMenu
        property var warning: ({})
        width: 270
        // Plain, for the same reason as ThemedDialog's.
        Material.roundedScale: appTheme.radius
        background: Rectangle {
            color: ignoreMenu.Material.dialogColor
            radius: Math.min(10, appTheme.radius)
            border.color: appTheme.surface0
        }
        function choose(scope) {
            dialog.error = ""
            dialog.saving = true
            riskCenter.ignore(dialog.paneId, warning.id, scope)
        }
        onClosed: list.forceActiveFocus()
        MenuItem { text: qsTr("Ignore this one"); onTriggered: ignoreMenu.choose("warning") }
        MenuItem { text: qsTr("Ignore this rule in this file"); onTriggered: ignoreMenu.choose("file") }
        MenuItem { text: qsTr("Ignore this rule in this project"); onTriggered: ignoreMenu.choose("project") }
    }

    contentItem: Column {
        spacing: 0
        ListView {
            id: list
            objectName: "riskList"
            width: parent.width
            height: Math.min(contentHeight, (dialog.parent ? dialog.parent.height : 600) * 0.6)
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: dialog.warnings
            activeFocusOnTab: true
            // The model is replaced when a warning goes: stay near it.
            property int wanted: 0
            onCurrentIndexChanged: if (currentIndex >= 0) wanted = currentIndex
            onModelChanged: Qt.callLater(() => { currentIndex = Math.min(wanted, count - 1) })
            ScrollBar.vertical: ScrollBar {}
            Keys.onPressed: (event) => {
                const w = dialog.warnings[currentIndex]
                if (!w) return
                if (event.key === Qt.Key_I) dialog.openIgnoreMenu(currentIndex)
                else if (event.key === Qt.Key_S || event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                    if (w.showsChange) dialog.showChange(w)
                } else return
                event.accepted = true
            }
            delegate: Rectangle {
                id: item
                required property var modelData
                required property int index
                readonly property alias ignoreButton: ignore
                width: list.width
                height: row.implicitHeight + 16
                color: ListView.isCurrentItem && list.count > 1 ? Qt.rgba(1, 1, 1, 0.05) : "transparent"
                TapHandler { onTapped: { list.currentIndex = item.index; list.forceActiveFocus() } }
                RowLayout {
                    id: row
                    x: 24
                    y: 8
                    width: parent.width - 36
                    spacing: 4
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        Label {
                            Layout.fillWidth: true
                            text: item.modelData.message
                            textFormat: Text.PlainText
                            color: item.modelData.counts ? appTheme.error : appTheme.warning
                            wrapMode: Text.Wrap
                        }
                        Label {
                            Layout.fillWidth: true
                            objectName: "riskLocation"
                            // path:line when the warning is about one line.
                            text: item.modelData.location || item.modelData.path
                            textFormat: Text.PlainText
                            color: appTheme.subtext0
                            font.pixelSize: 12
                            wrapMode: Text.WrapAnywhere
                        }
                    }
                    Button {
                        flat: true
                        visible: item.modelData.showsChange
                        text: qsTr("Show change")
                        onClicked: dialog.showChange(item.modelData)
                    }
                    Button {
                        id: ignore
                        flat: true
                        enabled: !dialog.saving
                        text: qsTr("Ignore") + " ▾"
                        onClicked: dialog.openIgnoreMenu(item.index)
                    }
                }
            }
        }
        Label {
            visible: dialog.error.length > 0
            x: 24
            width: parent.width - 48
            topPadding: 8
            text: dialog.error
            textFormat: Text.PlainText
            color: appTheme.error
            wrapMode: Text.Wrap
        }
        Label {
            x: 24
            width: parent.width - 48
            topPadding: 8
            bottomPadding: 16
            text: qsTr("Cortland only warns: nothing was blocked, and the agent wasn't told. Preferences lists what you ignore.")
            color: appTheme.overlay0
            font.pixelSize: 12
            wrapMode: Text.Wrap
        }
    }
}
