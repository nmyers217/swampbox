import QtQuick
import QtQuick.Shapes

// GPU CurveRenderer circular progress / loading spinner ring.
Item {
  id: root

  property real progress: 0
  property bool loading: false
  property bool spinning: true
  property color color: "white"
  property color trackColor: "transparent"
  property real thickness: 2

  implicitWidth: 20
  implicitHeight: 20

  readonly property real r: Math.max(1, Math.min(width, height) / 2 - thickness / 2)

  Shape {
    anchors.fill: parent
    preferredRendererType: Shape.CurveRenderer

    RotationAnimator on rotation {
      from: 0
      to: 360
      duration: 900
      loops: Animation.Infinite
      running: root.loading && root.visible && root.spinning
    }

    ShapePath {
      strokeColor: root.loading ? "transparent" : root.trackColor
      strokeWidth: root.thickness
      fillColor: "transparent"
      capStyle: ShapePath.FlatCap
      PathAngleArc {
        centerX: root.width / 2
        centerY: root.height / 2
        radiusX: root.r
        radiusY: root.r
        startAngle: 0
        sweepAngle: 360
      }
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
        // Quantize to 60 steps (~1px on the bar ring) to cut CurveRenderer re-tessellation ~4-5x.
        sweepAngle: root.loading
          ? 105
          : Math.max(0.01, Math.round(Math.max(0, Math.min(1, root.progress)) * 60) / 60) * 360
      }
    }
  }
}
