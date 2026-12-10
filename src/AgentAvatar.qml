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
    // Eyes on the dark face are light. On a colored face they are dark or
    // light by the face's luminance (as Theme::accentForeground does), so a
    // light theme's deeper red or green still gets light eyes.
    readonly property color darkInk: appTheme.dark ? appTheme.crust : Qt.darker(appTheme.foreground, 1.2)
    readonly property color lightInk: appTheme.dark ? appTheme.foreground : appTheme.background
    function luminance(c) {
        const lin = v => v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4)
        return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b)
    }
    readonly property color eyeColor: !coloredFace ? appTheme.foreground
                                    : luminance(faceColor) > 0.179 ? darkInk : lightInk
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

        // Eye centers and sizes, in the face tile's 50x80 units. Sized to
        // read at header size (15 px, where a unit is 0.15 px). At that size
        // the 1 px edge is ~7 units, so eyes stay within x 7..43.
        readonly property real eyeY: avatar.pose === "working" ? 50 : 36
        // Eyes are at least ~10 units apart so they stay two eyes at 15 px.
        readonly property real leftX: avatar.pose === "lead" ? 18 : 14
        readonly property real rightX: avatar.pose === "lead" ? 37.5 : 36
        readonly property real eyeW: avatar.pose === "ready" ? 13
                                   : avatar.pose === "done" ? 12
                                   : avatar.pose === "lead" ? 9 : 11
        readonly property real eyeH: avatar.pose === "ready" ? 20
                                   : avatar.pose === "done" ? 6
                                   : avatar.pose === "idle" ? 8 : 17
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
                    id: eye
                    visible: avatar.pose !== "failed"
                    anchors.centerIn: parent
                    width: parent.width
                    height: parent.height
                    radius: Math.min(width, height) / 2
                    color: avatar.eyeColor
                    opacity: avatar.pose === "idle" ? 0.55 : 1
                    // The lead's blink squashes the eye about its center.
                    transform: Scale {
                        origin.y: eye.height / 2
                        yScale: avatar.pose === "lead" && avatar.moving ? face.blink : 1
                    }
                }
                // X eye.
                Repeater {
                    model: avatar.pose === "failed" ? [45, -45] : []
                    Rectangle {
                        required property real modelData
                        anchors.centerIn: parent
                        width: 18 * avatar.u
                        height: 6 * avatar.u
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
            NumberAnimation { target: face; property: "blink"; to: 0.2; duration: 90 }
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
