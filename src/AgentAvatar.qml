import QtQuick

// "Panes": the small character at the start of a pane's header that shows
// what the pane's agent is doing. Drawn in a 100-unit box: a lavender side
// tile and a taller face tile with two eyes. Poses:
//   working  dark face, eyes looking down, a line in the side tile that fills
//   ready    amber face, wide round eyes, a slow pulse (needs you)
//   done     green face, closed eyes
//   failed   red face, X eyes
//   lead     dark face, eyes to the right, blinking now and then (a task lead
//            waiting on its workers)
//   idle     dark face, dim half-closed eyes
// Motion only runs while `animate` is on and the window is active and not
// minimized; otherwise each pose is shown still.
Item {
    id: avatar
    property string pose: "idle"
    property bool animate: true
    readonly property bool moving: animate && Window.active && Window.visibility !== Window.Minimized
                                   && Window.visibility !== Window.Hidden
    readonly property real u: width / 100

    implicitWidth: 15
    implicitHeight: 15

    readonly property color faceColor: pose === "ready" ? appTheme.warning
                                     : pose === "done" ? appTheme.success
                                     : pose === "failed" ? appTheme.error
                                     : appTheme.surface
    readonly property bool coloredFace: pose === "ready" || pose === "done" || pose === "failed"
    // Eyes on a colored face are dark; on the dark face they are light.
    readonly property color darkInk: appTheme.dark ? appTheme.crust : Qt.darker(appTheme.foreground, 1.2)
    readonly property color eyeColor: coloredFace ? darkInk : appTheme.foreground
    readonly property color lavender: Qt.tint(appTheme.palette(4), Qt.alpha(appTheme.palette(5), 0.35))

    // Side tile.
    Rectangle {
        x: 6 * avatar.u; y: 22 * avatar.u
        width: 34 * avatar.u; height: 56 * avatar.u
        radius: 8 * avatar.u
        color: avatar.lavender
        // Working: a short line that slowly fills and starts over.
        Rectangle {
            id: progressLine
            property real fill: 0.6
            visible: avatar.pose === "working"
            x: 7 * avatar.u
            y: (56 / 2 - 3) * avatar.u
            width: 20 * avatar.u * (avatar.moving ? fill : 0.6)
            height: Math.max(1, 6 * avatar.u)
            radius: height / 2
            color: appTheme.surface
            NumberAnimation on fill {
                running: avatar.moving && avatar.pose === "working"
                from: 0.1; to: 1; duration: 3000
                loops: Animation.Infinite
                easing.type: Easing.InOutSine
            }
        }
    }

    // Face tile.
    Rectangle {
        id: face
        property real pulse: 1
        x: 44 * avatar.u; y: 10 * avatar.u
        width: 50 * avatar.u; height: 80 * avatar.u
        radius: 12 * avatar.u
        color: avatar.faceColor
        // The dark face is close to the header's own color: an edge keeps
        // the tile readable at header size.
        border.width: avatar.coloredFace ? 0 : Math.max(1, 3 * avatar.u)
        border.color: appTheme.surface2
        opacity: avatar.pose === "ready" && avatar.moving ? pulse : 1
        SequentialAnimation on pulse {
            running: avatar.moving && avatar.pose === "ready"
            loops: Animation.Infinite
            NumberAnimation { from: 1; to: 0.55; duration: 1200; easing.type: Easing.InOutSine }
            NumberAnimation { from: 0.55; to: 1; duration: 1200; easing.type: Easing.InOutSine }
        }

        // Eye centers and sizes, in the face tile's 50x80 units.
        readonly property real eyeY: avatar.pose === "working" ? 50 : 36
        readonly property real leftX: avatar.pose === "lead" ? 24 : 14
        readonly property real rightX: avatar.pose === "lead" ? 40 : 36
        readonly property real eyeW: avatar.pose === "ready" ? 12
                                   : avatar.pose === "done" ? 13
                                   : avatar.pose === "idle" ? 10 : 9
        readonly property real eyeH: avatar.pose === "ready" ? 12
                                   : avatar.pose === "done" ? 4
                                   : avatar.pose === "idle" ? 5 : 10
        // Lead: a blink every 4 to 6 seconds.
        property real blink: 1

        Repeater {
            model: [face.leftX, face.rightX]
            Item {
                required property real modelData
                x: (modelData - face.eyeW / 2) * avatar.u
                y: (face.eyeY - face.eyeH / 2) * avatar.u
                width: face.eyeW * avatar.u
                height: face.eyeH * avatar.u
                // Round, dash, or half-closed eye.
                Rectangle {
                    visible: avatar.pose !== "failed"
                    anchors.centerIn: parent
                    width: parent.width
                    height: Math.max(1, parent.height * (avatar.pose === "lead" && avatar.moving ? face.blink : 1))
                    radius: Math.min(width, height) / 2
                    color: avatar.eyeColor
                    opacity: avatar.pose === "idle" ? 0.45 : 1
                }
                // X eye.
                Repeater {
                    model: avatar.pose === "failed" ? [45, -45] : []
                    Rectangle {
                        required property real modelData
                        anchors.centerIn: parent
                        width: 12 * avatar.u
                        height: Math.max(1, 3.5 * avatar.u)
                        radius: height / 2
                        rotation: modelData
                        antialiasing: true
                        color: avatar.eyeColor
                    }
                }
            }
        }

        SequentialAnimation {
            id: blinkAnim
            NumberAnimation { target: face; property: "blink"; to: 0.1; duration: 90 }
            NumberAnimation { target: face; property: "blink"; to: 1; duration: 110 }
        }
        Timer {
            running: avatar.moving && avatar.pose === "lead"
            repeat: true
            interval: 5000
            onTriggered: {
                blinkAnim.restart()
                interval = 4000 + Math.round(Math.random() * 2000)
            }
        }
    }
}
