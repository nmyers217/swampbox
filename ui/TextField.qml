import QtQuick
import qs.Commons
import "../theme" as SwampTheme

// Styled single-line input with optional leading glyph, placeholder, and clear button.
Rectangle {
  id: root

  property alias text: input.text
  property alias inputActiveFocus: input.activeFocus
  property alias tabStop: input.activeFocusOnTab
  property string placeholder: ""
  property string leadingGlyph: ""
  property real leadingGlyphSize: 15
  property color leadingGlyphColor: SwampTheme.Palette.secondary
  property bool clearable: false
  property real clearGlyphSize: 13
  property bool hintable: false

  signal accepted()
  signal textEdited()
  signal cleared()
  signal keyPressed(var event)

  function focusInput() {
    input.forceActiveFocus()
    input.selectAll()
  }

  height: 36
  radius: 10
  color: SwampTheme.Palette.fill
  border.width: 1
  border.color: input.activeFocus ? SwampTheme.Palette.accent : SwampTheme.Palette.hairline

  Row {
    anchors.fill: parent
    anchors.leftMargin: 10
    anchors.rightMargin: root.clearable ? 6 : 10
    spacing: 8

    Glyph {
      visible: root.leadingGlyph !== ""
      anchors.verticalCenter: parent.verticalCenter
      name: root.leadingGlyph
      size: root.leadingGlyphSize
      color: root.leadingGlyphColor
    }

    TextInput {
      id: input
      readonly property bool isHintTarget: root.hintable
      function hintActivate() { root.focusInput() }
      activeFocusOnTab: true
      anchors.verticalCenter: parent.verticalCenter
      width: Math.max(
        60,
        parent.width
          - (root.leadingGlyph !== "" ? root.leadingGlyphSize + 8 : 0)
          - (clearBtn.visible ? clearBtn.implicitWidth + 8 : 0)
      )
      height: parent.height
      verticalAlignment: TextInput.AlignVCenter
      color: SwampTheme.Palette.text
      selectionColor: SwampTheme.Palette.accent
      selectedTextColor: SwampTheme.Palette.accentText
      readonly property var _styleFont: Style.font
      font.family: Style.fontFamily
      font.pixelSize: Math.max(12, _styleFont.body)
      renderType: Text.NativeRendering
      font.hintingPreference: Font.PreferVerticalHinting
      selectByMouse: true
      clip: true
      onAccepted: root.accepted()
      onTextEdited: root.textEdited()
      Keys.onPressed: function(event) { root.keyPressed(event) }

      CrispText {
        anchors.fill: parent
        verticalAlignment: Text.AlignVCenter
        visible: input.text === ""
        text: root.placeholder
        role: "caption"
      }
    }

    HitButton {
      id: clearBtn
      activeFocusOnTab: false
      visible: root.clearable && input.text !== ""
      anchors.verticalCenter: parent.verticalCenter
      glyph: "close"
      glyphSize: root.clearGlyphSize
      circular: true
      onClicked: {
        input.text = ""
        root.cleared()
      }
    }
  }
}
