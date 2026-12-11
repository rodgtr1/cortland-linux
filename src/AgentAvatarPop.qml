import QtQuick

// The avatar's pop: when a pane turns to needs you, done or failed, a big
// copy of its avatar grows out of the header avatar (whose top-left corner
// this item sits on), reacts, and shrinks back into it. The outer panes
// burst apart and snap back, then the face reacts by pose: a double bump
// (needs you), a hop (done) or a head shake (failed). A label beside it
// names the state. The header hides its own avatar while `running`.
Item {
    id: pop
    property int smallSize: 20
    property int bigSize: 64
    property int duration: 1200
    property real fontPixelSize: 12
    property string pose: "ready"
    readonly property bool running: anim.running
    // 0..1 across the reaction; the motions below are functions of it.
    property real react: 0

    function play(p) {
        pose = p
        anim.restart()
    }

    visible: running
    width: content.width
    height: content.height
    transformOrigin: Item.TopLeft
    scale: smallSize / bigSize

    Item {
        id: content
        width: row.width
        height: bigSize
        transformOrigin: Item.TopLeft
        // A hop for done, a head shake for failed, two bumps for needs you.
        x: pop.pose === "failed" ? bigSize * 0.08 * Math.sin(pop.react * 8 * Math.PI) * (1 - pop.react) : 0
        y: pop.pose !== "done" ? 0
           : pop.react < 0.55 ? -bigSize * 0.14 * Math.sin(pop.react / 0.55 * Math.PI)
           : pop.react < 0.85 ? -bigSize * 0.05 * Math.sin((pop.react - 0.55) / 0.3 * Math.PI)
           : 0
        scale: pop.pose === "ready" ? 1 + 0.06 * Math.abs(Math.sin(pop.react * 2 * Math.PI)) : 1

        Row {
            id: row
            spacing: Math.round(bigSize / 8)
            Item {
                width: bigSize
                height: bigSize
                // A backing in the header's color, a little larger than the
                // mark, so terminal text doesn't show through the gaps.
                Rectangle {
                    x: -2; y: -2
                    width: bigSize + 4; height: bigSize + 4
                    radius: bigSize / 10 + 2
                    color: appTheme.mantle
                }
                AgentAvatar {
                    id: big
                    width: bigSize
                    height: bigSize
                    pose: pop.pose
                    animate: false
                }
            }
            Rectangle {
                id: pill
                y: Math.round(bigSize * 0.28)
                width: label.implicitWidth + 2 * Math.round(fontPixelSize * 0.75)
                height: label.implicitHeight + Math.round(fontPixelSize * 0.5)
                radius: height / 2
                color: big.faceColor
                Text {
                    id: label
                    anchors.centerIn: parent
                    text: pop.pose === "ready" ? qsTr("needs you")
                        : pop.pose === "done" ? qsTr("done")
                        : qsTr("failed")
                    color: big.eyeColor
                    font.pixelSize: fontPixelSize
                    font.weight: Font.DemiBold
                }
            }
        }
    }

    SequentialAnimation {
        id: anim
        PropertyAction { target: pop; property: "react"; value: 0 }
        PropertyAction { target: big; property: "burst"; value: 0 }
        PropertyAction { target: pill; property: "opacity"; value: 1 }
        PropertyAction { target: pop; property: "scale"; value: pop.smallSize / pop.bigSize }
        NumberAnimation { target: pop; property: "scale"; to: 1.1; duration: pop.duration * 0.16; easing.type: Easing.OutQuad }
        NumberAnimation { target: pop; property: "scale"; to: 1; duration: pop.duration * 0.1; easing.type: Easing.InOutQuad }
        ParallelAnimation {
            NumberAnimation { target: pop; property: "react"; from: 0; to: 1; duration: pop.duration * 0.46 }
            SequentialAnimation {
                NumberAnimation { target: big; property: "burst"; to: 1; duration: pop.duration * 0.1; easing.type: Easing.OutQuad }
                NumberAnimation { target: big; property: "burst"; to: 0; duration: pop.duration * 0.16; easing.type: Easing.OutBack }
            }
        }
        PauseAnimation { duration: pop.duration * 0.12 }
        ParallelAnimation {
            NumberAnimation { target: pop; property: "scale"; to: pop.smallSize / pop.bigSize; duration: pop.duration * 0.16; easing.type: Easing.InQuad }
            NumberAnimation { target: pill; property: "opacity"; to: 0; duration: pop.duration * 0.1 }
        }
    }
}
