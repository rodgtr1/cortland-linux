import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// One agent edit waiting for review: the file, its diff, and the decision.
// The decision answers the agent's own permission question, so this is the
// only prompt the person sees.
Rectangle {
    id: card
    required property var request
    property bool expanded: true
    readonly property real inner: width - 20
    // Why it's asking, from the policy (approval::reasonName).
    readonly property string why: {
        switch (request.reason) {
        case "outside_project": return qsTr("Outside this pane's project, %1.").arg(request.project)
        case "no_project": return qsTr("This pane has no project, so every edit is reviewed.")
        case "ask_mode": return qsTr("Approvals are set to Ask, so every edit is reviewed.")
        case "always_ask": return qsTr("Matches an always_ask rule, so it is always reviewed.")
        case "ambiguous": return qsTr("Its path leads somewhere else through a link, so it is always reviewed.")
        }
        // From a cortlandd that doesn't send the reason yet.
        return request.alwaysAsk ? qsTr("Matches an always_ask rule, so it is always reviewed.") : ""
    }

    color: appTheme.background
    border.color: request.alwaysAsk ? appTheme.palette(3) : appTheme.muted
    border.width: 1
    radius: Math.min(4, appTheme.radius)
    implicitHeight: content.height + 20
    clip: true

    // A small text button that fits a narrow sidebar.
    component CardButton: Rectangle {
        id: btn
        property string label
        property bool primary: false
        signal clicked()
        implicitWidth: btnText.implicitWidth + 18
        implicitHeight: 26
        radius: Math.min(4, appTheme.radius)
        color: primary ? appTheme.accent : btnHover.hovered ? Qt.lighter(appTheme.surface, 1.3) : appTheme.surface
        Text {
            id: btnText
            anchors.centerIn: parent
            text: btn.label
            color: btn.primary ? appTheme.accentForeground : appTheme.foreground
            font.pixelSize: 12
            font.weight: btn.primary ? Font.DemiBold : Font.Normal
        }
        HoverHandler { id: btnHover; cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: btn.clicked() }
    }

    Column {
        id: content
        x: 10
        y: 10
        width: card.inner
        spacing: 6

        Item {
            width: content.width
            height: nameText.implicitHeight
            Text {
                id: toggle
                text: card.expanded ? "▾" : "▸"
                color: appTheme.foreground
                font.pixelSize: 12
            }
            Text {
                id: nameText
                x: toggle.width + 6
                width: parent.width - x - counts.width - 8
                text: card.request.name + (card.request.isNew ? qsTr(" (new file)") : "")
                color: appTheme.foreground
                font.pixelSize: 12
                font.weight: Font.Medium
                elide: Text.ElideMiddle
            }
            Row {
                id: counts
                anchors.right: parent.right
                spacing: 6
                Text { text: "+" + card.request.added; color: appTheme.palette(2); font.pixelSize: 11 }
                Text { text: "−" + card.request.removed; color: appTheme.palette(1); font.pixelSize: 11 }
            }
            TapHandler { onTapped: card.expanded = !card.expanded }
        }
        Text {
            width: content.width
            text: card.request.directory
            color: appTheme.foreground
            opacity: 0.55
            font.pixelSize: 10
            textFormat: Text.PlainText
            elide: Text.ElideMiddle
        }
        // The rule that made it ask. The same words as on the Mac.
        Text {
            visible: text.length > 0
            width: content.width
            text: card.why
            color: appTheme.palette(3)
            font.pixelSize: 10
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
        }
        // Who is asking and for how long, as on the Mac.
        Text {
            id: waiting
            width: content.width
            property real now: Date.now()
            Timer { interval: 1000; running: card.visible; repeat: true; onTriggered: waiting.now = Date.now() }
            text: {
                const s = Math.max(0, Math.floor((now - card.request.requestedAt) / 1000))
                const elapsed = s < 60 ? s + "s" : s < 3600 ? Math.floor(s / 60) + "m " + (s % 60) + "s"
                              : Math.floor(s / 3600) + "h " + Math.floor((s % 3600) / 60) + "m"
                return qsTr("%1 · waiting %2").arg(automation.paneLabel(card.request.paneId)).arg(elapsed)
            }
            color: appTheme.foreground
            opacity: 0.7
            font.pixelSize: 11
            textFormat: Text.PlainText
            elide: Text.ElideRight
        }

        // The diff: changed lines tinted, line numbers in a gutter. Long lines
        // scroll sideways inside the card.
        Flickable {
            id: flick
            visible: card.expanded
            width: content.width
            height: Math.min(diffColumn.height, 320)
            contentWidth: diffColumn.width
            contentHeight: diffColumn.height
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar {}

            Column {
                id: diffColumn
                width: Math.max(flick.width, widest + 44)
                property real widest: 0
                Repeater {
                    model: card.request.lines
                    delegate: Rectangle {
                        required property var modelData
                        width: diffColumn.width
                        height: lineText.implicitHeight
                        color: modelData.kind === "add" ? Qt.rgba(appTheme.palette(2).r, appTheme.palette(2).g, appTheme.palette(2).b, 0.14)
                             : modelData.kind === "del" ? Qt.rgba(appTheme.palette(1).r, appTheme.palette(1).g, appTheme.palette(1).b, 0.14)
                             : "transparent"
                        Text {
                            width: 36
                            horizontalAlignment: Text.AlignRight
                            text: modelData.kind === "hunk" ? "" : (modelData.kind === "add" ? modelData.newLine : modelData.oldLine) || ""
                            color: appTheme.foreground
                            opacity: 0.35
                            font.family: "monospace"
                            font.pixelSize: 11
                        }
                        Text {
                            id: lineText
                            x: 44
                            text: (modelData.kind === "add" ? "+ " : modelData.kind === "del" ? "- " : modelData.kind === "hunk" ? "" : "  ") + modelData.text
                            color: modelData.kind === "hunk" ? appTheme.accent : appTheme.foreground
                            opacity: modelData.kind === "ctx" ? 0.7 : 1
                            font.family: "monospace"
                            font.pixelSize: 11
                            textFormat: Text.PlainText
                            Component.onCompleted: diffColumn.widest = Math.max(diffColumn.widest, implicitWidth)
                        }
                    }
                }
            }
        }

        Row {
            spacing: 6
            CardButton {
                label: qsTr("Reject")
                onClicked: approvals.resolve(card.request.id, false, "none")
            }
            CardButton {
                label: qsTr("Approve")
                primary: true
                onClicked: approvals.resolve(card.request.id, true, "none")
            }
        }
        // Not for a path that always asks: nothing remembered can cover it.
        Text {
            id: rememberButton
            visible: !card.request.alwaysAsk
            text: qsTr("Approve and remember…")
            color: appTheme.foreground
            opacity: rememberHover.hovered ? 1 : 0.7
            font.pixelSize: 11
            font.underline: rememberHover.hovered
            HoverHandler { id: rememberHover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: rememberMenu.popup(rememberButton, 0, rememberButton.height) }
            Menu {
                id: rememberMenu
                Material.roundedScale: appTheme.radius
                font.pixelSize: 12
                // As wide as its longest item, on a plain background, as ChangesPanel's.
                width: {
                    let w = 160
                    for (let i = 0; i < count; ++i) w = Math.max(w, itemAt(i).implicitWidth)
                    return Math.ceil(w) + leftPadding + rightPadding
                }
                background: Rectangle {
                    color: appTheme.surface
                    radius: Math.min(6, appTheme.radius)
                    border.color: appTheme.surface0
                }
                MenuItem { text: qsTr("This file, while this pane is open"); onTriggered: approvals.resolve(card.request.id, true, "file") }
                MenuItem { text: qsTr("This folder, while this pane is open"); onTriggered: approvals.resolve(card.request.id, true, "folder") }
                MenuItem { text: qsTr("Every edit in this pane, while it's open"); onTriggered: approvals.resolve(card.request.id, true, "session") }
            }
        }
    }
}
