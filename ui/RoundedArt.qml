import QtQuick
import QtQuick.Effects
import QtQuick.Shapes
import QtQuick.Window
import "../theme" as SwampTheme

// HiDPI artwork cover: analytical GPU CurveRenderer for both circles and rounded squares
// so corners stay razor-smooth at any fractional DPI without MultiEffect mask jaggedness.
Item {
  id: root

  property url source: ""
  property string glyph: "note"
  property bool circle: false
  property bool dim: false
  property color fill: SwampTheme.Palette.bubble
  property color foreground: SwampTheme.Palette.tertiary
  property real radius: Math.max(4, Math.round(width * 0.16))
  readonly property bool ready: img.status === Image.Ready

  implicitWidth: 44
  implicitHeight: 44

  readonly property real dpr: {
    const win = root.Window.window
    return (win && win.devicePixelRatio) || Screen.devicePixelRatio || 1
  }
  readonly property real clampedRadius: Math.max(0, Math.min(radius, Math.min(width, height) / 2))

  Rectangle {
    anchors.fill: parent
    radius: root.circle ? width / 2 : root.clampedRadius
    color: root.fill
    visible: img.status !== Image.Ready

    Glyph {
      anchors.centerIn: parent
      name: root.glyph
      color: root.foreground
      opacity: root.circle ? 0.72 : 1.0
      size: Math.max(root.circle ? 10 : 12, Math.round(root.width * (root.circle ? 0.48 : 0.42)))
    }
  }

  Image {
    id: img
    anchors.fill: parent
    source: root.source
    fillMode: Image.PreserveAspectCrop
    asynchronous: true
    cache: false
    smooth: true
    mipmap: true
    retainWhileLoading: true
    sourceSize: Qt.size(
      Math.max(1, Math.ceil(root.width * Math.max(2, root.dpr))),
      Math.max(1, Math.ceil(root.height * Math.max(2, root.dpr)))
    )
    visible: false
  }

  // Analytical GPU CurveRenderer rounded square
  Shape {
    anchors.fill: parent
    visible: !root.circle && img.status === Image.Ready && width > 0 && height > 0
    preferredRendererType: Shape.CurveRenderer
    opacity: root.dim ? 0.55 : 1.0

    ShapePath {
      strokeWidth: -1
      strokeColor: "transparent"
      fillItem: img
      fillTransform: {
        const iw = Math.max(1, img.implicitWidth) / root.dpr
        const ih = Math.max(1, img.implicitHeight) / root.dpr
        const k = Math.max(root.width / iw, root.height / ih)
        return PlanarTransform.fromAffineMatrix(
          k, 0, 0, k,
          (root.width - iw * k) / 2,
          (root.height - ih * k) / 2
        )
      }

      startX: root.clampedRadius
      startY: 0
      PathLine { x: root.width - root.clampedRadius; y: 0 }
      PathAngleArc {
        centerX: root.width - root.clampedRadius
        centerY: root.clampedRadius
        radiusX: root.clampedRadius
        radiusY: root.clampedRadius
        startAngle: -90
        sweepAngle: 90
        moveToStart: false
      }
      PathLine { x: root.width; y: root.height - root.clampedRadius }
      PathAngleArc {
        centerX: root.width - root.clampedRadius
        centerY: root.height - root.clampedRadius
        radiusX: root.clampedRadius
        radiusY: root.clampedRadius
        startAngle: 0
        sweepAngle: 90
        moveToStart: false
      }
      PathLine { x: root.clampedRadius; y: root.height }
      PathAngleArc {
        centerX: root.clampedRadius
        centerY: root.height - root.clampedRadius
        radiusX: root.clampedRadius
        radiusY: root.clampedRadius
        startAngle: 90
        sweepAngle: 90
        moveToStart: false
      }
      PathLine { x: 0; y: root.clampedRadius }
      PathAngleArc {
        centerX: root.clampedRadius
        centerY: root.clampedRadius
        radiusX: root.clampedRadius
        radiusY: root.clampedRadius
        startAngle: 180
        sweepAngle: 90
        moveToStart: false
      }
    }
  }

  // Analytical GPU CurveRenderer circle
  Shape {
    anchors.fill: parent
    visible: root.circle && img.status === Image.Ready && width > 0 && height > 0
    preferredRendererType: Shape.CurveRenderer
    opacity: root.dim ? 0.72 : 1.0
    layer.enabled: root.circle && root.dim
    layer.textureSize: Qt.size(Math.max(1, Math.ceil(width * root.dpr)), Math.max(1, Math.ceil(height * root.dpr)))
    layer.effect: MultiEffect { saturation: -0.75 }

    ShapePath {
      strokeWidth: -1
      strokeColor: "transparent"
      fillItem: img
      fillTransform: {
        const iw = Math.max(1, img.implicitWidth) / root.dpr
        const ih = Math.max(1, img.implicitHeight) / root.dpr
        const k = Math.max(root.width / iw, root.height / ih)
        return PlanarTransform.fromAffineMatrix(
          k, 0, 0, k,
          (root.width - iw * k) / 2,
          (root.height - ih * k) / 2
        )
      }
      PathAngleArc {
        centerX: root.width / 2
        centerY: root.height / 2
        radiusX: root.width / 2
        radiusY: root.height / 2
        startAngle: 0
        sweepAngle: 360
      }
    }
  }
}
