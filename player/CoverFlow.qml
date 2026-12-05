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

  readonly property var prevItem: (currentIdx > 0 && currentIdx - 1 < queueItems.length) ? queueItems[currentIdx - 1] : null
  readonly property var nextItem: (currentIdx >= 0 && currentIdx + 1 < queueItems.length) ? queueItems[currentIdx + 1] : null

  implicitWidth: 320
  implicitHeight: 204

  // Previous cover (left wing)
  Item {
    width: 108
    height: 108
    anchors.verticalCenter: parent.verticalCenter
    anchors.left: parent.left
    anchors.leftMargin: 6
    opacity: root.prevItem ? 0.58 : 0.14
    scale: leftArea.containsMouse && root.prevItem ? 1.04 : 0.96
    Behavior on scale { NumberAnimation { duration: Style.duration(140); easing.type: Easing.OutCubic } }

    UI.RoundedArt {
      anchors.fill: parent
      radius: 12
      source: root.prevItem ? (root.prevItem.thumb || "") : ""
      dim: true
    }

    MouseArea {
      id: leftArea
      anchors.fill: parent
      hoverEnabled: true
      acceptedButtons: Qt.LeftButton | Qt.RightButton
      cursorShape: root.prevItem ? Qt.PointingHandCursor : Qt.ArrowCursor
      onClicked: function(mouse) {
        if (mouse.button === Qt.RightButton) root.switchStyleRequested()
        else if (root.svc && root.prevItem) root.svc.transport("previous")
      }
    }
  }

  // Next cover (right wing)
  Item {
    width: 108
    height: 108
    anchors.verticalCenter: parent.verticalCenter
    anchors.right: parent.right
    anchors.rightMargin: 6
    opacity: root.nextItem ? 0.58 : 0.14
    scale: rightArea.containsMouse && root.nextItem ? 1.04 : 0.96
    Behavior on scale { NumberAnimation { duration: Style.duration(140); easing.type: Easing.OutCubic } }

    UI.RoundedArt {
      anchors.fill: parent
      radius: 12
      source: root.nextItem ? (root.nextItem.thumb || "") : ""
      dim: true
    }

    MouseArea {
      id: rightArea
      anchors.fill: parent
      hoverEnabled: true
      acceptedButtons: Qt.LeftButton | Qt.RightButton
      cursorShape: root.nextItem ? Qt.PointingHandCursor : Qt.ArrowCursor
      onClicked: function(mouse) {
        if (mouse.button === Qt.RightButton) root.switchStyleRequested()
        else if (root.svc && root.nextItem) root.svc.transport("next")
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
