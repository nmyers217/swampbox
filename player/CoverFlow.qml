import QtQuick
import qs.Commons
import "../theme" as SwampTheme
import "../ui" as UI

// Side-by-side Cover Flow artwork strip (`flow` artwork style).
// Click previous/next covers to skip; right-click to swap back to CD Wheel.
Item {
  id: root

  property var svc: null
  property bool calmMotion: false
  signal switchStyleRequested()

  readonly property var queueItems: (svc && svc.queue && Array.isArray(svc.queue.items)) ? svc.queue.items : []
  readonly property int currentIdx: (svc && svc.queue && typeof svc.queue.index === "number") ? svc.queue.index : -1

  implicitWidth: 320
  implicitHeight: 204

  Repeater {
    model: [-1, 1]

    Item {
      required property int modelData
      readonly property bool isPrev: modelData < 0
      readonly property int targetIdx: root.currentIdx + modelData
      readonly property var item: (root.currentIdx >= 0 && targetIdx >= 0 && targetIdx < root.queueItems.length)
        ? root.queueItems[targetIdx] : null

      width: 108
      height: 108
      anchors.verticalCenter: parent.verticalCenter
      anchors.left: isPrev ? parent.left : undefined
      anchors.right: isPrev ? undefined : parent.right
      anchors.leftMargin: isPrev ? 6 : 0
      anchors.rightMargin: isPrev ? 0 : 6
      opacity: item ? 0.58 : 0.14
      scale: wingArea.containsMouse && item ? 1.04 : 0.96
      Behavior on scale { NumberAnimation { duration: Style.duration(140); easing.type: Easing.OutCubic } }

      UI.RoundedArt {
        anchors.fill: parent
        radius: 12
        source: parent.item ? (parent.item.thumb || "") : ""
        dim: true
      }

      MouseArea {
        id: wingArea
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        cursorShape: parent.item ? Qt.PointingHandCursor : Qt.ArrowCursor
        onClicked: function(mouse) {
          if (mouse.button === Qt.RightButton) root.switchStyleRequested()
          else if (root.svc && parent.item) root.svc.transport(parent.isPrev ? "previous" : "next")
        }
      }
    }
  }

  // Center hero cover
  Item {
    width: 184
    height: 184
    anchors.centerIn: parent
    z: 2

    UI.RoundedArt {
      anchors.fill: parent
      radius: 14
      source: root.svc ? root.svc.trackThumb : ""
      glyph: "note"
    }

    Rectangle {
      anchors.fill: parent
      radius: 14
      color: "transparent"
      border.width: 1
      border.color: SwampTheme.Palette.outline
    }

    MouseArea {
      anchors.fill: parent
      acceptedButtons: Qt.LeftButton | Qt.RightButton
      cursorShape: Qt.PointingHandCursor
      onClicked: function(mouse) {
        if (mouse.button === Qt.RightButton) root.switchStyleRequested()
        else if (root.svc) root.svc.transport("toggle")
      }
    }
  }
}
