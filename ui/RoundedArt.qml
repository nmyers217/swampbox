import QtQuick
import QtQuick.Effects
import QtQuick.Shapes
import QtQuick.Window
import "../theme" as SwampTheme

// HiDPI artwork cover: GPU CurveRenderer circle when `circle: true`, or 4x MSAA rounded square.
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

  Rectangle {
    anchors.fill: parent
    radius: root.circle ? width / 2 : root.radius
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

  Rectangle {
    id: mask
    width: root.width
    height: root.height
    radius: root.radius
    visible: false
    color: "white"
    layer.enabled: !root.circle
    layer.samples: 4
    layer.textureSize: Qt.size(Math.max(1, Math.ceil(width * root.dpr)), Math.max(1, Math.ceil(height * root.dpr)))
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
      Math.max(1, Math.ceil(root.width * (root.circle ? Math.max(2, root.dpr) : root.dpr))),
      Math.max(1, Math.ceil(root.height * (root.circle ? Math.max(2, root.dpr) : root.dpr)))
    )
    visible: !root.circle && img.status === Image.Ready
    opacity: root.dim ? 0.55 : 1.0
    layer.enabled: !root.circle
    layer.textureSize: Qt.size(Math.max(1, Math.ceil(width * root.dpr)), Math.max(1, Math.ceil(height * root.dpr)))
    layer.effect: MultiEffect {
      maskEnabled: true
      maskSource: mask
    }
  }

  Shape {
    anchors.fill: parent
    visible: root.circle && img.status === Image.Ready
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
