import QtQuick
import QtQuick.Effects
import QtQuick.Shapes
import QtQuick.Window

// GPU CurveRenderer circular artwork cover — zero polygon tessellation at any DPR or size.
Item {
  id: root

  property url source: ""
  property string glyph: "note"
  property color foreground: "white"
  property color fill: "transparent"
  property bool dim: false
  readonly property bool ready: img.status === Image.Ready

  implicitWidth: 32
  implicitHeight: 32

  readonly property real dpr: {
    const win = root.Window.window
    return (win && win.devicePixelRatio) || Screen.devicePixelRatio || 1
  }

  Rectangle {
    anchors.fill: parent
    radius: width / 2
    color: root.fill
    visible: img.status !== Image.Ready

    Glyph {
      anchors.centerIn: parent
      name: root.glyph
      color: root.foreground
      opacity: 0.72
      size: Math.max(10, Math.round(root.width * 0.48))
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

  Shape {
    anchors.fill: parent
    visible: img.status === Image.Ready
    preferredRendererType: Shape.CurveRenderer
    opacity: root.dim ? 0.72 : 1.0
    layer.enabled: root.dim
    layer.textureSize: Qt.size(
      Math.max(1, Math.ceil(width * root.dpr)),
      Math.max(1, Math.ceil(height * root.dpr))
    )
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
