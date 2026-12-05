import QtQuick
import "../theme" as SwampTheme
import "../ui" as UI

// Tactile spinning CD wheel queue strip (`dial` artwork style).
// Uses GPU CurveRenderer RoundArt + ProgressRing so circles stay smooth at 1.25x/HiDPI.
Item {
  id: root

  property var svc: null
  property bool compact: false
  property bool calmMotion: false
  property real progress: 0

  signal switchStyleRequested()

  readonly property var queueItems: (svc && svc.queue && Array.isArray(svc.queue.items)) ? svc.queue.items : []
  readonly property int currentIdx: (svc && svc.queue && typeof svc.queue.index === "number") ? svc.queue.index : -1
  readonly property bool playing: !!svc && svc.playing
  readonly property real heroSize: compact ? 64 : 148
  readonly property real sideSize: compact ? 34 : 52
  readonly property real outerSize: compact ? 24 : 36

  implicitWidth: 320
  implicitHeight: compact ? 74 : 212

  function trackAtOffset(offset) {
    if (offset === 0) {
      if (svc && svc.hasTrack) {
        return { thumb: svc.trackThumb, title: svc.trackTitle, queueIndex: currentIdx }
      }
      return null
    }
    const idx = currentIdx + offset
    if (idx < 0 || idx >= queueItems.length) return null
    const it = queueItems[idx]
    return it ? { thumb: it.thumb || "", title: it.title || "", queueIndex: typeof it.queueIndex === "number" ? it.queueIndex : idx } : null
  }

  // Hero album cover (Full size only, sits above the 5-disc wheel strip)
  Item {
    id: heroHolder
    visible: !root.compact
    anchors.horizontalCenter: parent.horizontalCenter
    anchors.top: parent.top
    width: root.heroSize
    height: root.heroSize

    UI.RoundedArt {
      anchors.fill: parent
      radius: 14
      source: root.svc ? root.svc.trackThumb : ""
      glyph: "note"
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

  // Tactile 5-CD wheel row
  Row {
    id: wheelRow
    anchors.horizontalCenter: parent.horizontalCenter
    anchors.bottom: parent.bottom
    spacing: root.compact ? 10 : 12

    Repeater {
      model: [-2, -1, 0, 1, 2]

      delegate: Item {
        id: slot
        required property int modelData
        readonly property int offset: modelData
        readonly property var itemData: root.trackAtOffset(offset)
        readonly property bool isCenter: offset === 0
        readonly property real discSize: isCenter
          ? (root.compact ? root.heroSize : 54)
          : (Math.abs(offset) === 1 ? root.sideSize : root.outerSize)

        width: discSize
        height: discSize
        anchors.verticalCenter: parent.verticalCenter
        opacity: itemData ? (isCenter ? 1.0 : (Math.abs(offset) === 1 ? 0.85 : 0.55)) : 0.16

        Item {
          id: spinner
          anchors.fill: parent

          RotationAnimator on rotation {
            from: 0
            to: 360
            duration: 14000
            loops: Animation.Infinite
            running: slot.isCenter && root.visible && root.playing && !root.calmMotion
          }

          UI.RoundArt {
            anchors.centerIn: parent
            width: parent.width - (slot.isCenter ? 6 : 2)
            height: parent.height - (slot.isCenter ? 6 : 2)
            source: slot.itemData ? slot.itemData.thumb : ""
            glyph: "note"
            fill: SwampTheme.Palette.bubble
            foreground: SwampTheme.Palette.tertiary
            dim: !slot.isCenter
          }

          // Subtle vinyl/CD spindle center hole
          Rectangle {
            anchors.centerIn: parent
            width: Math.max(6, Math.round(parent.width * 0.20))
            height: width
            radius: width / 2
            color: SwampTheme.Palette.card
            border.width: 1
            border.color: SwampTheme.Palette.outline
          }
        }

        UI.ProgressRing {
          anchors.fill: parent
          visible: slot.isCenter && !!root.svc && root.svc.hasTrack
          progress: root.progress
          thickness: 2.2
          color: SwampTheme.Palette.accent
          trackColor: SwampTheme.Palette.barTrack
        }

        MouseArea {
          anchors.fill: parent
          acceptedButtons: Qt.LeftButton | Qt.RightButton
          cursorShape: slot.itemData ? Qt.PointingHandCursor : Qt.ArrowCursor
          onClicked: function(mouse) {
            if (mouse.button === Qt.RightButton) {
              root.switchStyleRequested()
              return
            }
            if (!root.svc || !slot.itemData) return
            if (slot.isCenter) root.svc.transport("toggle")
            else if (slot.itemData.queueIndex >= 0) root.svc.queueJump(slot.itemData.queueIndex, false)
          }
        }
      }
    }
  }
}
