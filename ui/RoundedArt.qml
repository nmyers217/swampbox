import QtQuick
import QtQuick.Effects
import QtQuick.Window
import "../theme" as SwampTheme

// HiDPI rounded-square artwork cover with 4x MSAA mask and DPR-scaled textureSize.
// Delegates to CurveRenderer RoundArt when circle: true.
Item {
  id: root

  property url source: ""
  property string glyph: "note"
  property bool circle: false
  property bool dim: false
  property real radius: Math.max(4, Math.round(width * 0.16))

  implicitWidth: 44
  implicitHeight: 44

  readonly property real dpr: {
    const win = root.Window.window
    return (win && win.devicePixelRatio) || Screen.devicePixelRatio || 1
  }

  RoundArt {
    anchors.fill: parent
    visible: root.circle
    source: root.circle ? root.source : ""
    glyph: root.glyph
    fill: SwampTheme.Palette.bubble
    foreground: SwampTheme.Palette.tertiary
    dim: root.dim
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
    layer.textureSize: Qt.size(
      Math.max(1, Math.ceil(width * root.dpr)),
      Math.max(1, Math.ceil(height * root.dpr))
    )
  }

  Rectangle {
    anchors.fill: parent
    visible: !root.circle
    radius: root.radius
    color: SwampTheme.Palette.bubble

    Glyph {
      anchors.centerIn: parent
      visible: img.status !== Image.Ready
      name: root.glyph
      color: SwampTheme.Palette.tertiary
      size: Math.max(12, Math.round(root.width * 0.42))
    }
  }

  Image {
    id: img
    anchors.fill: parent
    visible: !root.circle
    source: !root.circle ? root.source : ""
    sourceSize: Qt.size(
      Math.max(1, Math.ceil(root.width * root.dpr)),
      Math.max(1, Math.ceil(root.height * root.dpr))
    )
    asynchronous: true
    cache: false
    smooth: true
    mipmap: true
    retainWhileLoading: true
    fillMode: Image.PreserveAspectCrop
    opacity: root.dim ? 0.55 : 1.0
    layer.enabled: !root.circle
    layer.textureSize: Qt.size(
      Math.max(1, Math.ceil(width * root.dpr)),
      Math.max(1, Math.ceil(height * root.dpr))
    )
    layer.effect: MultiEffect {
      maskEnabled: true
      maskSource: mask
    }
  }
}
