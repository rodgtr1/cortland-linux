import QtQuick
import QtQuick.Shapes

// A stroked 24-unit icon from the same SVG markup the panels use
// ('<path d="…"/><circle …/>'), drawn as vector shapes by the scene graph.
// Rendering the markup to a bitmap blurred at fractional scales (Interface
// size on top of Hyprland's); shapes stay sharp at any of them. Supports
// path, circle, rect (with rx), line, polyline, and polygon.
Item {
    id: icon
    property string svg: ""
    property color color: "white"
    // In the 24-unit box, as the markup's stroke-width was.
    property real strokeWidth: 1.8
    readonly property real box: 24

    implicitWidth: 16
    implicitHeight: 16

    function attrs(s) {
        const out = {}
        const re = /([\w-]+)="([^"]*)"/g
        let m
        while ((m = re.exec(s)) !== null) out[m[1]] = m[2]
        return out
    }
    function num(v, d) {
        const n = parseFloat(v)
        return isNaN(n) ? (d || 0) : n
    }
    // The markup as one SVG path.
    function toPath(markup) {
        const parts = []
        const re = /<(path|circle|rect|line|polyline|polygon)\b([^>]*)\/?>/g
        let m
        while ((m = re.exec(markup)) !== null) {
            const a = attrs(m[2])
            switch (m[1]) {
            case "path":
                parts.push(a.d || "")
                break
            case "circle": {
                const cx = num(a.cx), cy = num(a.cy), r = num(a.r)
                parts.push("M" + (cx - r) + " " + cy + "a" + r + " " + r + " 0 1 0 " + (2 * r) + " 0a"
                           + r + " " + r + " 0 1 0 " + (-2 * r) + " 0z")
                break
            }
            case "rect": {
                const x = num(a.x), y = num(a.y), w = num(a.width), h = num(a.height)
                const r = Math.min(num(a.rx, num(a.ry)), w / 2, h / 2)
                if (r <= 0) {
                    parts.push("M" + x + " " + y + "h" + w + "v" + h + "h" + (-w) + "z")
                } else {
                    parts.push("M" + (x + r) + " " + y + "h" + (w - 2 * r)
                               + "a" + r + " " + r + " 0 0 1 " + r + " " + r + "v" + (h - 2 * r)
                               + "a" + r + " " + r + " 0 0 1 " + (-r) + " " + r + "h" + (-(w - 2 * r))
                               + "a" + r + " " + r + " 0 0 1 " + (-r) + " " + (-r) + "v" + (-(h - 2 * r))
                               + "a" + r + " " + r + " 0 0 1 " + r + " " + (-r) + "z")
                }
                break
            }
            case "line":
                parts.push("M" + num(a.x1) + " " + num(a.y1) + "L" + num(a.x2) + " " + num(a.y2))
                break
            case "polyline":
            case "polygon": {
                const pts = (a.points || "").trim().split(/[\s,]+/).map(Number)
                if (pts.length < 4) break
                let d = "M" + pts[0] + " " + pts[1]
                for (let i = 2; i + 1 < pts.length; i += 2) d += "L" + pts[i] + " " + pts[i + 1]
                parts.push(m[1] === "polygon" ? d + "z" : d)
                break
            }
            }
        }
        return parts.join("")
    }
    readonly property string pathData: toPath(svg)

    Shape {
        anchors.fill: parent
        preferredRendererType: Shape.CurveRenderer
        ShapePath {
            scale: Qt.size(icon.width / icon.box, icon.height / icon.box)
            fillColor: "transparent"
            strokeColor: icon.color
            // The stroke isn't scaled with the path: it's in item pixels.
            strokeWidth: icon.strokeWidth * icon.width / icon.box
            capStyle: ShapePath.RoundCap
            joinStyle: ShapePath.RoundJoin
            PathSvg { path: icon.pathData }
        }
    }
}
