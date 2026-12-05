import QtQuick
import QtQuick.Shapes

// GPU CurveRenderer animated spinner arc. Runs only when visible.
Item {
  id: root

  property color color: "white"
  property real thickness: 2
  property bool spinning: true

  implicitWidth: 20
  implicitHeight: 20

  readonly property real r: Math.max(1, Math.min(width, height) / 2 - thickness / 2)

  Shape {
    id: arc
    anchors.fill: parent
    preferredRendererType: Shape.CurveRenderer

    RotationAnimator on rotation {
      from: 0
      to: 360
      duration: 900
      loops: Animation.Infinite
      running: root.visible && root.spinning
    }

    ShapePath {
      strokeColor: root.color
      strokeWidth: root.thickness
      fillColor: "transparent"
      capStyle: ShapePath.RoundCap
      PathAngleArc {
        centerX: root.width / 2
        centerY: root.height / 2
        radiusX: root.r
        radiusY: root.r
        startAngle: -90
        sweepAngle: 105
      }
    }
  }
}
