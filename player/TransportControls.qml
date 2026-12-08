import QtQuick
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Scrub bar, timestamps, quality badge, ad-skip banner, full transport buttons, like/dislike, and volume.
Column {
  id: root

  property var svc: null
  property bool compact: false
  property bool small: false

  property real scrubPreview: -1
  readonly property real displayPos: scrubPreview >= 0 ? scrubPreview : (svc ? svc.livePosition : 0)
  readonly property real duration: svc ? svc.duration : 0
  readonly property bool playing: !!svc && svc.playing
  readonly property bool buffering: !!svc && svc.buffering
  readonly property bool adPlaying: !!svc && svc.adPlaying

  spacing: small ? 6 : 10

  // Ad-skip banner when an advertisement is playing
  Rectangle {
    visible: root.adPlaying
    width: parent.width
    height: 30
    radius: 8
    color: SwampTheme.Palette.fillHover
    border.width: 1
    border.color: SwampTheme.Palette.outline

    Row {
      anchors.fill: parent
      anchors.leftMargin: 10
      anchors.rightMargin: 6
      spacing: 8

      UI.CrispText {
        anchors.verticalCenter: parent.verticalCenter
        width: Math.max(40, parent.width - skipBtn.implicitWidth - 10)
        text: "Advertisement"
        role: "caption"
        font.weight: Font.Bold
      }

      UI.HitButton {
        id: skipBtn
        anchors.verticalCenter: parent.verticalCenter
        label: (root.svc && root.svc.player.adSkippable) ? "Skip ad" : "Wait…"
        solid: !!(root.svc && root.svc.player.adSkippable)
        enabled: !!(root.svc && root.svc.player.adSkippable)
        onClicked: if (root.svc) root.svc.skipAd()
      }
    }
  }

  // Scrub slider + timestamps + audio quality pill
  Column {
    visible: !root.small
    width: parent.width
    spacing: 2

    UI.LineSlider {
      id: seekSlider
      width: parent.width
      from: 0
      to: Math.max(1, root.duration)
      value: root.displayPos
      enabledInput: !!root.svc && root.svc.hasTrack && !root.adPlaying && root.duration > 0
      onMoved: function(v) { root.scrubPreview = v }
      onCommitted: function(v) {
        root.scrubPreview = -1
        if (root.svc) root.svc.seek(v)
      }
    }

    Item {
      width: parent.width
      height: 16

      UI.CrispText {
        anchors.left: parent.left
        anchors.verticalCenter: parent.verticalCenter
        text: Model.fmtTime(root.displayPos)
        role: "caption"
      }

      Rectangle {
        visible: !!root.svc && root.svc.qualityText !== "" && !root.compact
        anchors.centerIn: parent
        width: qualText.implicitWidth + 10
        height: 16
        radius: 4
        color: SwampTheme.Palette.fill

        UI.CrispText {
          id: qualText
          anchors.centerIn: parent
          text: root.svc ? root.svc.qualityText : ""
          role: "caption"
          font.pixelSize: 10
        }
      }

      UI.CrispText {
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        text: root.duration > 0 ? Model.fmtTime(root.duration) : "0:00"
        role: "caption"
      }
    }
  }

  // Main transport row
  Item {
    width: parent.width
    height: root.small ? 34 : 42

    Row {
      anchors.centerIn: parent
      spacing: root.small ? 8 : 14

      UI.HitButton {
        visible: !root.small
        anchors.verticalCenter: parent.verticalCenter
        glyph: "shuffle"
        glyphSize: 15
        circular: true
        active: !!root.svc && root.svc.shuffled
        tooltip: "Shuffle"
        onClicked: if (root.svc) root.svc.toggleShuffle()
      }

      UI.HitButton {
        anchors.verticalCenter: parent.verticalCenter
        glyph: "previous"
        glyphSize: root.small ? 16 : 18
        circular: true
        tooltip: "Previous"
        onClicked: if (root.svc) root.svc.transport("previous")
      }

      Item {
        width: root.small ? 34 : 42
        height: width
        anchors.verticalCenter: parent.verticalCenter

        UI.HitButton {
          anchors.fill: parent
          glyph: root.playing ? "pause" : "play"
          glyphSize: root.small ? 16 : 20
          circular: true
          solid: true
          tooltip: root.playing ? "Pause" : "Play"
          onClicked: if (root.svc) root.svc.transport(root.playing ? "pause" : "play")
        }

        UI.LoadingRing {
          anchors.fill: parent
          anchors.margins: -3
          visible: root.buffering || (!!root.svc && root.svc.engineStarting)
          thickness: 2
          color: SwampTheme.Palette.accent
        }
      }

      UI.HitButton {
        anchors.verticalCenter: parent.verticalCenter
        glyph: "next"
        glyphSize: root.small ? 16 : 18
        circular: true
        tooltip: "Next"
        onClicked: if (root.svc) root.svc.transport("next")
      }

      UI.HitButton {
        visible: !root.small
        anchors.verticalCenter: parent.verticalCenter
        glyph: (root.svc && root.svc.repeatMode === "ONE") ? "repeat-one" : "repeat"
        glyphSize: 15
        circular: true
        active: !!root.svc && root.svc.repeatMode !== "NONE"
        tooltip: root.svc ? Model.repeatLabel(root.svc.repeatMode) : "Repeat"
        onClicked: if (root.svc) root.svc.cycleRepeat()
      }
    }
  }

  // Volume + Like / Dislike row (hidden in Small size)
  Row {
    visible: !root.small
    width: parent.width
    spacing: 8

    UI.HitButton {
      id: muteBtn
      anchors.verticalCenter: parent.verticalCenter
      glyph: (!root.svc || root.svc.muted || root.svc.volume === 0)
        ? "volume-mute"
        : (root.svc.volume < 45 ? "volume-low" : "volume-high")
      glyphSize: 15
      circular: true
      tooltip: (root.svc && root.svc.muted) ? "Unmute" : "Mute"
      onClicked: if (root.svc) root.svc.setMuted(!root.svc.muted)
    }

    UI.LineSlider {
      anchors.verticalCenter: parent.verticalCenter
      width: Math.max(60, parent.width - muteBtn.implicitWidth - likeRow.implicitWidth - 16)
      from: 0
      to: 100
      value: root.svc ? (root.svc.muted ? 0 : root.svc.volume) : 0
      onMoved: function(v) { if (root.svc) root.svc.setVolume(Math.round(v)) }
      onCommitted: function(v) { if (root.svc) root.svc.setVolume(Math.round(v)) }
    }

    Row {
      id: likeRow
      anchors.verticalCenter: parent.verticalCenter
      spacing: 4

      UI.HitButton {
        glyph: (root.svc && root.svc.likeStatus === "LIKE") ? "heart-fill" : "heart"
        glyphSize: 15
        circular: true
        active: !!root.svc && root.svc.likeStatus === "LIKE"
        tooltip: (root.svc && root.svc.likeStatus === "LIKE") ? "Remove like" : "Like"
        onClicked: if (root.svc) root.svc.toggleLike()
      }

      UI.HitButton {
        glyph: "thumb-down"
        glyphSize: 15
        circular: true
        active: !!root.svc && root.svc.likeStatus === "DISLIKE"
        tooltip: "Dislike"
        onClicked: if (root.svc) root.svc.dislikeCurrent()
      }
    }
  }
}
