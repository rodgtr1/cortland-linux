import QtQuick

// "Panes": the character at the start of a pane's header that shows what the
// pane's agent is doing. It is the Cortland logo's four panes, drawn in a
// 100-unit box: white top left, lavender top right, slate bottom left, and
// the dark bottom-right pane, the largest, as the face with two eyes. Poses:
//   working  dark face, eyes looking down, a line in the lavender pane fills
//   ready    amber face, wide eyes, a slow pulse (needs you)
//   done     green face, closed eyes
//   failed   red face, X eyes
//   lead     dark face, eyes to the right, blinking now and then (a task lead
//            waiting on its workers)
//   idle     dark face, dim half-closed eyes
// At pop size (`detail`) the outer panes show the logo's text lines, and
// `burst` pushes them away from the face (AgentAvatarPop animates it).
// Motion only runs while `animate` is on and the window is active and not
// minimized; otherwise each pose is shown still.
Item {
    id: avatar
    property string pose: "idle"
    property bool animate: true
    property real burst: 0
    readonly property bool detail: width >= 40
    readonly property bool moving: animate && Window.active && Window.visibility !== Window.Minimized
                                   && Window.visibility !== Window.Hidden
    readonly property real u: width / 100
    // Each pane's corner radius: slightly soft, about 1.5 px in a header.
    readonly property real cornerRadius: Math.max(1, 10 * u)

    implicitWidth: 20
    implicitHeight: 20

    readonly property bool coloredFace: pose === "ready" || pose === "done" || pose === "failed"
    readonly property color faceColor: pose === "ready" ? appTheme.warning
                                     : pose === "done" ? appTheme.success
                                     : pose === "failed" ? appTheme.error
                                     : appTheme.surface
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

    // The logo's colors. Its white pane turns light grey on a light theme so
    // it still stands off a light header.
    readonly property color whitePane: appTheme.dark ? "#f7f8fa" : "#c9ccd8"
    readonly property color lavenderPane: "#bcc3df"
    readonly property color slatePane: "#7e8399"

    // The logo's layout in pixels: a left column 41 units wide split at 46,
    // a right column split at 33.4. The gaps between panes are what make it
    // four panes, so the edges sit on whole pixels and a gap is never under
    // 1 px.
    readonly property int gapPx: Math.max(1, Math.round(3 * u))
    readonly property int leftW: Math.round(41 * u)
    readonly property int rightX: leftW + gapPx
    readonly property int whiteH: Math.round(46 * u)
    readonly property int lavenderH: Math.round(33.4 * u)
    readonly property int faceY: lavenderH + gapPx

    // Outer panes: geometry (px), the logo's text lines (units, inside the
    // pane), and the way each moves in a burst (units per burst = 1).
    readonly property var outer: [
        { x: 0, y: 0, w: leftW, h: whiteH, color: whitePane, dx: -7, dy: -7,
          lines: [[7, 9.4, 23], [7, 16.4, 18], [7, 23.4, 21], [7, 30.5, 15]] },
        { x: rightX, y: 0, w: width - rightX, h: lavenderH, color: lavenderPane, dx: 4, dy: -8,
          lines: [[7, 7.8, 27], [7, 14.8, 20], [7, 21.9, 24]] },
        { x: 0, y: whiteH + gapPx, w: leftW, h: height - whiteH - gapPx, color: slatePane, dx: -8, dy: 4,
          lines: [[7, 8.8, 20], [7, 15.8, 24], [7, 22.9, 17]] }
    ]

    Repeater {
        model: avatar.outer
        Rectangle {
            id: paneTile
            required property var modelData
            required property int index
            x: modelData.x + modelData.dx * avatar.burst * avatar.u
            y: modelData.y + modelData.dy * avatar.burst * avatar.u
            width: modelData.w
            height: modelData.h
            color: modelData.color
            radius: avatar.cornerRadius
            Repeater {
                model: avatar.detail ? paneTile.modelData.lines : []
                Rectangle {
                    required property var modelData
                    x: modelData[0] * avatar.u
                    y: modelData[1] * avatar.u
                    width: modelData[2] * avatar.u
                    height: 3 * avatar.u
                    radius: height / 2
                    color: Qt.darker(paneTile.modelData.color, 1.18)
                }
            }
        }
    }

    // Working: a line in the lavender pane that slowly fills and starts over.
    Rectangle {
        id: progressLine
        property real fill: 0.6
        visible: avatar.pose === "working"
        x: avatar.rightX + (7 + 4 * avatar.burst) * avatar.u
        y: (7.8 - 8 * avatar.burst) * avatar.u
        width: 27 * avatar.u * (avatar.moving ? fill : 0.6)
        height: Math.max(1, 3 * avatar.u)
        radius: height / 2
        color: appTheme.surface
        NumberAnimation on fill {
            running: avatar.moving && avatar.pose === "working"
            from: 0.1; to: 1; duration: 3000
            loops: Animation.Infinite
            easing.type: Easing.InOutSine
        }
    }

    // Face pane.
    Rectangle {
        id: face
        property real pulse: 1
        x: avatar.rightX; y: avatar.faceY
        width: avatar.width - avatar.rightX; height: avatar.height - avatar.faceY
        color: avatar.faceColor
        radius: avatar.cornerRadius
        // The dark face is close to the header's own color: an edge keeps
        // the pane readable at header size.
        border.width: avatar.coloredFace ? 0 : Math.max(1, 3 * avatar.u)
        border.color: appTheme.surface2
        opacity: avatar.pose === "ready" && avatar.moving ? pulse : 1
        SequentialAnimation on pulse {
            running: avatar.moving && avatar.pose === "ready"
            loops: Animation.Infinite
            NumberAnimation { from: 1; to: 0.55; duration: 1200; easing.type: Easing.InOutSine }
            NumberAnimation { from: 0.55; to: 1; duration: 1200; easing.type: Easing.InOutSine }
        }

        // Eyes, as fractions of the face's width (both size and position),
        // so they scale with it. At 20 px the face is about 11x13 px and a
        // working eye about 2x3 px.
        readonly property real eyeY: avatar.pose === "working" ? 0.58 : 0.45
        readonly property var eyeXs: avatar.pose === "lead" ? [0.45, 0.8] : [0.3, 0.7]
        readonly property real eyeW: avatar.pose === "ready" ? 0.22
                                   : avatar.pose === "lead" ? 0.15 : 0.19
        readonly property real eyeH: avatar.pose === "ready" ? 0.32
                                   : avatar.pose === "done" ? 0.09
                                   : avatar.pose === "idle" ? 0.12 : 0.27
        // Lead: a blink every 4 to 6 seconds.
        property real blink: 1

        Repeater {
            model: face.eyeXs
            Item {
                required property real modelData
                readonly property real cx: modelData * face.width
                readonly property real cy: face.eyeY * face.height
                x: cx - width / 2
                y: cy - height / 2
                width: Math.max(1, face.eyeW * face.width)
                height: Math.max(1, face.eyeH * face.width)
                // Round, dash, or half-closed eye.
                Rectangle {
                    id: eye
                    visible: avatar.pose !== "failed"
                    anchors.fill: parent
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
                        width: 0.32 * face.width
                        height: Math.max(1, 0.1 * face.width)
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
