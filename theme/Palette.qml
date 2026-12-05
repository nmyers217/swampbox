pragma Singleton

import QtQuick
import qs.Commons
import qs.Commons as Commons

QtObject {
  id: palette

  property color accent: Commons.Color.accent
  readonly property color text: Commons.Color.popups.text
  readonly property bool light: (text.r + text.g + text.b) / 3 < 0.5
  readonly property color card: Util.alpha(Commons.Color.popups.background, 1)
  readonly property color glass: Qt.tint(card, Qt.rgba(0, 0, 0, light ? 0.03 : 0.06))
  readonly property color accentText: Util.alpha(Commons.Color.popups.background, 1)
  readonly property color fill: Util.alpha(text, 0.07)
  readonly property color fillHover: Util.alpha(text, 0.12)
  readonly property color fillPressed: Util.alpha(text, 0.17)
  readonly property color hover: fillHover
  readonly property color selected: Util.alpha(text, 0.14)
  readonly property color bubble: Util.alpha(text, 0.13)
  readonly property color secondary: Util.alpha(text, 0.78)
  readonly property color tertiary: Util.alpha(text, 0.66)
  readonly property color barTrack: Util.alpha(text, 0.22)
  readonly property color outline: Util.alpha(text, 0.15)
  readonly property color hairline: Util.alpha(text, 0.10)
  readonly property color edge: Util.alpha(text, 0.16)
  readonly property color danger: Commons.Color.urgent
}
