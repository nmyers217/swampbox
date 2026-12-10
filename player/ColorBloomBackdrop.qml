import QtQuick
import QtQuick.Effects
import QtQuick.Window
import qs.Commons
import "../theme" as SwampTheme

// Elevated Swampbox backdrop: album-art color bloom + optional Hyprland frosted glass,
// clipped cleanly to rounded corners WITHOUT putting foreground text/icons inside a MultiEffect.
Item {
  id: root

  property url artworkSource: ""
  property bool albumColors: true
  property bool compositorBlur: false
  property bool calmMotion: false
  property real radius: 16

  readonly property real dpr: {
    const win = root.Window.window
    return (win && win.devicePixelRatio) || Screen.devicePixelRatio || 1
  }

  // Solid base surface (semi-transparent when real compositor blur is active)
  Rectangle {
    id: baseRect
    anchors.fill: parent
    radius: root.radius
    color: {
      const c = SwampTheme.Palette.card
      const alpha = root.compositorBlur ? (SwampTheme.Palette.light ? 0.58 : 0.52) : 0.96
      return Qt.rgba(c.r, c.g, c.b, alpha)
    }
  }

  // Rounded mask for the blurred album-art bloom layer only
  Rectangle {
    id: backdropMask
    width: root.width
    height: root.height
    radius: root.radius
    visible: false
    color: "white"
    layer.enabled: root.visible && root.albumColors && root.artworkSource !== ""
    layer.samples: 4
    layer.textureSize: Qt.size(
      Math.max(1, Math.ceil(width * root.dpr)),
      Math.max(1, Math.ceil(height * root.dpr))
    )
  }

  // Dual-buffer cross-fading blurred artwork bloom
  Item {
    id: bloomContainer
    anchors.fill: parent
    visible: root.visible && root.albumColors && root.artworkSource !== ""
    layer.enabled: visible
    layer.textureSize: Qt.size(
      Math.max(1, Math.ceil(width * root.dpr)),
      Math.max(1, Math.ceil(height * root.dpr))
    )
    layer.effect: MultiEffect {
      maskEnabled: true
      maskSource: backdropMask
    }

    property int activeSlot: 0
    property url slot0Url: ""
    property url slot1Url: ""

    function pushArtwork(nextUrl) {
      if (!nextUrl) return
      if (activeSlot === 0) {
        if (slot0Url === nextUrl) return
        slot1Url = nextUrl
        activeSlot = 1
      } else {
        if (slot1Url === nextUrl) return
        slot0Url = nextUrl
        activeSlot = 0
      }
    }

    Connections {
      target: root
      function onArtworkSourceChanged() { bloomContainer.pushArtwork(root.artworkSource) }
    }
    Component.onCompleted: pushArtwork(root.artworkSource)

    Repeater {
      model: 2
      delegate: Image {
        required property int index
        anchors.fill: parent
        source: index === 0 ? bloomContainer.slot0Url : bloomContainer.slot1Url
        fillMode: Image.PreserveAspectCrop
        asynchronous: true
        cache: false
        sourceSize: Qt.size(160, 160)
        opacity: bloomContainer.activeSlot === index
          ? (SwampTheme.Palette.light
              ? (root.compositorBlur ? 0.18 : 0.22)
              : (root.compositorBlur ? 0.22 : 0.36))
          : 0.0
        Behavior on opacity {
          NumberAnimation {
            duration: root.calmMotion ? 0 : Style.duration(260)
            easing.type: Easing.OutCubic
          }
        }
        layer.enabled: bloomContainer.visible && opacity > 0.001
        layer.effect: MultiEffect {
          blurEnabled: true
          blur: 0.85
          blurMax: 48
          saturation: 0.28
        }
      }
    }

    // High-contrast legibility scrim over the blurred artwork bloom
    Rectangle {
      anchors.fill: parent
      gradient: Gradient {
        GradientStop {
          position: 0.0
          color: SwampTheme.Palette.light
            ? Qt.rgba(1, 1, 1, root.compositorBlur ? 0.22 : 0.42)
            : Qt.rgba(0, 0, 0, root.compositorBlur ? 0.10 : 0.26)
        }
        GradientStop {
          position: 0.55
          color: SwampTheme.Palette.light
            ? Qt.rgba(1, 1, 1, root.compositorBlur ? 0.34 : 0.56)
            : Qt.rgba(0, 0, 0, root.compositorBlur ? 0.22 : 0.44)
        }
        GradientStop {
          position: 1.0
          color: SwampTheme.Palette.light
            ? Qt.rgba(1, 1, 1, root.compositorBlur ? 0.48 : 0.72)
            : Qt.rgba(0, 0, 0, root.compositorBlur ? 0.36 : 0.64)
        }
      }
    }
  }

  // Crisp outer 1px hairline border
  Rectangle {
    anchors.fill: parent
    radius: root.radius
    color: "transparent"
    border.width: 1
    border.color: SwampTheme.Palette.outline
  }
}
