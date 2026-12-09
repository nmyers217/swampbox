import QtQuick
import qs.Commons
import "../theme" as SwampTheme

// Clean horizontal slider for seek bar, volume, and preamp/EQ controls.
Item {
  id: root

  property real from: 0
  property real to: 1
  property real value: 0
  property real stepSize: 0
  property bool enabledInput: true
  property color fillColor: SwampTheme.Palette.accent
  property color trackColor: SwampTheme.Palette.barTrack
  property real trackHeight: 4

  signal moved(real newValue)
  signal committed(real newValue)

  activeFocusOnTab: visible && enabledInput
  Accessible.role: Accessible.Slider

  function nudge(dir) {
    if (!enabledInput) return
    const span = to - from
    if (span <= 0) return
    const step = stepSize > 0 ? stepSize : (span / 20)
    const next = Math.max(from, Math.min(to, value + dir * step))
    committed(next)
  }

  Keys.onPressed: function(event) {
    if (!enabledInput) return
    if (event.key === Qt.Key_Left || event.key === Qt.Key_Down) nudge(-1)
    else if (event.key === Qt.Key_Right || event.key === Qt.Key_Up) nudge(1)
    else if (event.key === Qt.Key_Home) committed(from)
    else if (event.key === Qt.Key_End) committed(to)
    else return
    event.accepted = true
  }

  readonly property real ratio: {
    const span = root.to - root.from
    if (span <= 0) return 0
    return Math.max(0, Math.min(1, (root.value - root.from) / span))
  }

  implicitWidth: 160
  implicitHeight: 20

  function valueFromX(px) {
    const span = root.to - root.from
    if (width <= 0 || span <= 0) return root.from
    const r = Math.max(0, Math.min(1, px / width))
    return root.from + r * span
  }

  Rectangle {
    id: track
    anchors.verticalCenter: parent.verticalCenter
    width: parent.width
    height: (dragArea.containsMouse || dragArea.pressed || root.activeFocus) ? root.trackHeight + 2 : root.trackHeight
    radius: height / 2
    color: root.trackColor
    border.width: root.activeFocus ? 1 : 0
    border.color: SwampTheme.Palette.accent

    Behavior on height { NumberAnimation { duration: Style.duration(100); easing.type: Easing.OutCubic } }

    Rectangle {
      width: Math.max(0, Math.min(parent.width, parent.width * root.ratio))
      height: parent.height
      radius: parent.radius
      color: root.fillColor
    }
  }

  Rectangle {
    id: knob
    readonly property real sz: dragArea.pressed ? 13 : ((dragArea.containsMouse || root.activeFocus) ? 11 : 0)
    width: sz
    height: sz
    radius: sz / 2
    anchors.verticalCenter: track.verticalCenter
    x: Math.max(0, Math.min(root.width - width, root.width * root.ratio - width / 2))
    color: SwampTheme.Palette.text
    border.width: root.activeFocus ? 2 : 0
    border.color: SwampTheme.Palette.accent
    visible: sz > 0
    Behavior on width { NumberAnimation { duration: Style.duration(100); easing.type: Easing.OutCubic } }
    Behavior on height { NumberAnimation { duration: Style.duration(100); easing.type: Easing.OutCubic } }
  }

  MouseArea {
    id: dragArea
    anchors.fill: parent
    enabled: root.enabledInput
    hoverEnabled: true
    cursorShape: Qt.PointingHandCursor
    onPressed: function(mouse) { root.moved(root.valueFromX(mouse.x)) }
    onPositionChanged: function(mouse) { if (pressed) root.moved(root.valueFromX(mouse.x)) }
    onReleased: function(mouse) { root.committed(root.valueFromX(mouse.x)) }
  }
}
