import QtQuick
import qs.Commons
import "../theme" as SwampTheme

// Transient confirmation pill shown briefly after executing a Command Palette action.
Rectangle {
  id: root

  property string message: ""
  property bool shown: false
  readonly property bool skipHints: true

  function show(text) {
    if (!text) return
    message = String(text)
    shown = true
    hideTimer.restart()
  }

  function hide() {
    hideTimer.stop()
    shown = false
  }

  visible: shown || opacity > 0.01
  opacity: shown ? 1 : 0
  scale: shown ? 1 : 0.96
  z: 35

  width: Math.min(parent ? parent.width - 28 : 300, row.implicitWidth + 22)
  height: 30
  radius: 15
  color: SwampTheme.Palette.card
  border.width: 1
  border.color: SwampTheme.Palette.accent

  Behavior on opacity {
    NumberAnimation {
      duration: root.shown ? Style.duration(140) : Style.duration(120)
      easing.type: Easing.OutCubic
    }
  }
  Behavior on scale {
    NumberAnimation {
      duration: root.shown ? Style.duration(140) : Style.duration(120)
      easing.type: Easing.Bezier
      easing.bezierCurve: Style.easeOut
    }
  }

  Timer {
    id: hideTimer
    interval: 1800
    onTriggered: root.shown = false
  }

  Row {
    id: row
    anchors.centerIn: parent
    spacing: 6

    Glyph {
      anchors.verticalCenter: parent.verticalCenter
      name: "check"
      size: 13
      color: SwampTheme.Palette.accent
    }

    CrispText {
      anchors.verticalCenter: parent.verticalCenter
      width: Math.min(implicitWidth, root.parent ? root.parent.width - 68 : 240)
      text: root.message
      role: "caption"
      font.weight: Font.Bold
      color: SwampTheme.Palette.text
    }
  }
}
