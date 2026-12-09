import QtQuick
import qs.Commons
import qs.Ui as Ui
import "../theme" as SwampTheme

// Clean interactive icon/pill button with zero property collisions with qs.Ui.Button.
Item {
  id: root

  property string glyph: ""
  property string label: ""
  property string tooltip: ""
  property real glyphSize: 16
  property bool active: false
  property bool circular: false
  property bool solid: false
  property bool alignLeft: false
  property color foreground: active ? SwampTheme.Palette.accent : SwampTheme.Palette.text
  property color fillColor: "transparent"
  property real cornerRadius: circular ? Math.min(width, height) / 2 : Math.max(6, Style.cornerRadius)

  signal clicked()

  readonly property bool hovered: area.containsMouse
  readonly property bool pressed: area.pressed

  activeFocusOnTab: visible && enabled
  property bool isHintTarget: true
  function hintActivate() { clicked() }
  Accessible.role: Accessible.Button
  Accessible.name: label || tooltip || glyph
  Accessible.checked: active

  Keys.onReturnPressed: function(event) { root.clicked(); event.accepted = true }
  Keys.onEnterPressed: function(event) { root.clicked(); event.accepted = true }
  Keys.onSpacePressed: function(event) { root.clicked(); event.accepted = true }

  implicitWidth: Math.max(28, contentRow.implicitWidth + (label ? 16 : 12))
  implicitHeight: Math.max(28, Math.max(glyphSize, contentRow.implicitHeight) + 10)

  Rectangle {
    anchors.fill: parent
    radius: root.cornerRadius
    color: {
      if (root.solid) return root.pressed ? Qt.darker(SwampTheme.Palette.accent, 1.15) : SwampTheme.Palette.accent
      if (root.fillColor.a > 0) return root.pressed ? Qt.darker(root.fillColor, 1.15) : root.fillColor
      if (root.pressed) return SwampTheme.Palette.fillPressed
      if (root.hovered || root.active || root.activeFocus) return SwampTheme.Palette.fillHover
      return "transparent"
    }
    border.width: root.activeFocus ? 2 : 0
    border.color: root.solid ? SwampTheme.Palette.text : SwampTheme.Palette.accent
    scale: root.pressed ? 0.95 : 1.0
    Behavior on scale { NumberAnimation { duration: Style.duration(90); easing.type: Easing.OutCubic } }
    Behavior on color { ColorAnimation { duration: Style.duration(110) } }
  }

  Row {
    id: contentRow
    anchors.verticalCenter: parent.verticalCenter
    anchors.horizontalCenter: root.alignLeft ? undefined : parent.horizontalCenter
    anchors.left: root.alignLeft ? parent.left : undefined
    anchors.leftMargin: root.alignLeft ? 10 : 0
    spacing: root.glyph && root.label ? 6 : 0

    Loader {
      visible: root.glyph !== ""
      active: root.glyph !== ""
      anchors.verticalCenter: parent.verticalCenter
      sourceComponent: Glyph {
        name: root.glyph
        size: root.glyphSize
        color: root.solid ? SwampTheme.Palette.accentText : root.foreground
      }
    }

    CrispText {
      visible: root.label !== ""
      anchors.verticalCenter: parent.verticalCenter
      text: root.label
      role: "body"
      font.weight: root.active || root.solid ? Font.Bold : Font.Normal
      color: root.solid ? SwampTheme.Palette.accentText : root.foreground
    }
  }

  MouseArea {
    id: area
    anchors.fill: parent
    hoverEnabled: true
    cursorShape: Qt.PointingHandCursor
    onClicked: root.clicked()
  }

  Loader {
    active: root.tooltip !== "" && area.containsMouse
    sourceComponent: Ui.PanelToolTip {
      parent: root
      visible: root.tooltip !== "" && area.containsMouse
      text: root.tooltip
      delay: 450
    }
  }
}
