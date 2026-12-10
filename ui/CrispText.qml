import QtQuick
import qs.Commons
import "../theme" as SwampTheme

// HiDPI crisp plain-text primitive matching Omarchy's terminal FreeType hinting.
// Always Text.PlainText (never AutoText) so untrusted YouTube metadata can never render markup.
Text {
  id: root

  // Semantic roles: "hero" | "heading" | "title" | "body" | "meta" | "caption"
  property string role: "body"

  textFormat: Text.PlainText
  renderType: Text.NativeRendering
  font.hintingPreference: Font.PreferVerticalHinting
  font.family: Style.fontFamily
  elide: Text.ElideRight

  readonly property var _styleFont: Style.font
  font.pixelSize: {
    const f = _styleFont
    switch (role) {
      case "hero": return Math.max(15, f.title + 2)
      case "heading": return Math.max(14, f.title + 1)
      case "title": return Math.max(13, f.body + 1)
      case "caption": return Math.max(11, f.body - 1)
      default: return Math.max(12, f.body)
    }
  }

  font.weight: (role === "hero" || role === "heading" || role === "title")
    ? Font.Bold
    : Font.Normal

  color: role === "meta"
    ? SwampTheme.Palette.secondary
    : role === "caption"
      ? SwampTheme.Palette.tertiary
      : SwampTheme.Palette.text
}
