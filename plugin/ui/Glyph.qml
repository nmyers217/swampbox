import QtQuick
import QtQuick.Controls.impl
import QtQuick.Window

// DPR-exact tinted SVG icon via Qt's native IconImage (no 1x MultiEffect offscreen blur).
Item {
  id: root

  property string name: "note"
  property real size: 16
  property color color: "white"

  implicitWidth: size
  implicitHeight: size

  readonly property real dpr: {
    const win = root.Window.window
    return (win && win.devicePixelRatio) || Screen.devicePixelRatio || 1
  }

  IconImage {
    anchors.centerIn: parent
    width: root.size
    height: root.size
    source: root.name ? Qt.resolvedUrl("icons/" + root.name + ".svg") : ""
    sourceSize: Qt.size(
      Math.max(1, Math.round(root.size * root.dpr)),
      Math.max(1, Math.round(root.size * root.dpr))
    )
    color: root.color
    mipmap: false
    smooth: true
  }
}
