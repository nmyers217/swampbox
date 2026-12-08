import QtQuick
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Full-featured, HiDPI Swampbox Mini-Player.
// Supports Full, Compact, and Small sizes; CD Wheel & Cover Flow; album-art color bloom +
// frosted glass; full transport, volume, like/dislike; and inline EQ, Sleep, Output, and Queue drawers.
UI.GlassPopup {
  id: root

  property var svc: null
  signal openLibraryRequested(string tab)

  readonly property string playerSize: {
    const v = svc ? String(svc.setting("playerSize", "full")) : "full"
    return (v === "compact" || v === "small") ? v : "full"
  }
  readonly property string compactKind: (svc && String(svc.setting("compactKind", "small")) === "compact") ? "compact" : "small"
  readonly property bool compact: playerSize === "compact" || playerSize === "small"
  readonly property bool small: playerSize === "small"
  readonly property bool compactWheel: !!svc && String(svc.setting("compactWheel", false)) === "true"
  readonly property string artworkStyle: (svc && String(svc.setting("artwork", "dial")) === "flow") ? "flow" : "dial"
  readonly property bool albumColors: !svc || String(svc.setting("albumColors", true)) !== "false"
  readonly property bool compositorBlur: !!svc && !!svc.glass && svc.glass.compositor
  readonly property bool calmMotionSetting: !!svc && String(svc.setting("motion", "full")) === "reduced"

  property string activeDrawer: ""

  calmMotion: calmMotionSetting
  cardWidth: small ? 324 : 364
  cardHeight: Math.round(mainCol.implicitHeight + 28)

  onOpenChanged: {
    if (!open) activeDrawer = ""
    if (svc) svc.positionObservers += open ? 1 : -1
  }
  Component.onDestruction: {
    if (open && svc) svc.positionObservers = Math.max(0, svc.positionObservers - 1)
  }

  function toggleSize() {
    if (!svc) return
    svc.saveSetting("playerSize", compact ? "full" : compactKind)
  }

  function toggleArtworkStyle() {
    if (!svc) return
    svc.saveSetting("artwork", artworkStyle === "dial" ? "flow" : "dial")
  }

  function toggleDrawer(name) {
    activeDrawer = (activeDrawer === name) ? "" : name
  }

  ColorBloomBackdrop {
    anchors.fill: parent
    artworkSource: root.svc ? root.svc.trackThumb : ""
    albumColors: root.albumColors
    compositorBlur: root.compositorBlur
    calmMotion: root.calmMotionSetting
    radius: 16
  }

  Column {
    id: mainCol
    anchors.left: parent.left
    anchors.right: parent.right
    anchors.top: parent.top
    anchors.margins: 14
    spacing: root.small ? 8 : 12

    // ---- Top header bar ----
    Item {
      width: parent.width
      height: 28

      Row {
        anchors.left: parent.left
        anchors.verticalCenter: parent.verticalCenter
        spacing: 6

        UI.Glyph {
          anchors.verticalCenter: parent.verticalCenter
          name: "note"
          size: 14
          color: SwampTheme.Palette.accent
        }

        UI.CrispText {
          anchors.verticalCenter: parent.verticalCenter
          text: (root.svc && root.svc.startingDaemon && !root.svc.connected)
            ? "Starting Swampbox…"
            : ((root.svc && root.svc.engine.status !== "ready")
              ? Model.engineLine(root.svc.engine, root.svc.account)
              : "Swampbox")
          role: "caption"
          font.weight: Font.Bold
          color: SwampTheme.Palette.secondary
        }
      }

      Row {
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        spacing: 4

        UI.HitButton {
          visible: !root.compact
          glyph: root.artworkStyle === "dial" ? "grid" : "radio"
          glyphSize: 14
          circular: true
          tooltip: root.artworkStyle === "dial" ? "Switch to Cover Flow" : "Switch to CD Wheel"
          onClicked: root.toggleArtworkStyle()
        }

        UI.HitButton {
          glyph: root.compact ? "expand" : "shrink"
          glyphSize: 14
          circular: true
          tooltip: root.compact ? "Expand player" : "Compact player"
          onClicked: root.toggleSize()
        }

        UI.HitButton {
          glyph: "search"
          glyphSize: 14
          circular: true
          tooltip: "Open Library & Search"
          onClicked: root.openLibraryRequested("home")
        }

        UI.HitButton {
          glyph: "gear"
          glyphSize: 14
          circular: true
          tooltip: "Settings"
          onClicked: root.openLibraryRequested("settings")
        }
      }
    }

    // ---- Sign-In / Engine Off notice banner ----
    Rectangle {
      visible: !!root.svc && (!root.svc.engineReady || !root.svc.signedIn)
      width: parent.width
      height: 38
      radius: 10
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
          width: Math.max(40, parent.width - (noticeBtn.visible ? noticeBtn.implicitWidth + 10 : 0))
          text: (root.svc && root.svc.startingDaemon && !root.svc.connected)
            ? "Starting Swampbox…"
            : ((!root.svc || !root.svc.engineReady)
              ? Model.engineLine(root.svc ? root.svc.engine : null, root.svc ? root.svc.account : null)
              : "Sign in for your library & playlists")
          role: "caption"
          font.weight: Font.Bold
        }

        UI.HitButton {
          id: noticeBtn
          visible: !(root.svc && root.svc.startingDaemon && !root.svc.connected)
          anchors.verticalCenter: parent.verticalCenter
          label: (!root.svc || root.svc.engine.status === "stopped") ? "Start" : "Sign in"
          solid: true
          onClicked: {
            if (!root.svc) return
            if (root.svc.engine.status === "stopped") root.svc.startEngine()
            else root.svc.beginSignIn()
          }
        }
      }
    }

    // ---- Full-size artwork showcase (CD Wheel OR Cover Flow) ----
    Item {
      visible: !root.compact
      width: parent.width
      height: root.artworkStyle === "dial" ? 212 : 204

      CdWheel {
        anchors.fill: parent
        visible: root.artworkStyle === "dial"
        svc: root.svc
        compact: false
        calmMotion: root.calmMotionSetting
        progress: (root.svc && root.svc.duration > 0) ? Math.min(1, root.svc.livePosition / root.svc.duration) : 0
        onSwitchStyleRequested: root.toggleArtworkStyle()
      }

      CoverFlow {
        anchors.fill: parent
        visible: root.artworkStyle === "flow"
        svc: root.svc
        calmMotion: root.calmMotionSetting
        onSwitchStyleRequested: root.toggleArtworkStyle()
      }
    }

    // ---- Compact/Small CD Wheel option ----
    CdWheel {
      visible: root.compact && root.compactWheel
      width: parent.width
      svc: root.svc
      compact: true
      calmMotion: root.calmMotionSetting
      progress: (root.svc && root.svc.duration > 0) ? Math.min(1, root.svc.livePosition / root.svc.duration) : 0
      onSwitchStyleRequested: root.toggleArtworkStyle()
    }

    // ---- Track title + artist (centered in Full, beside cover in Compact/Small) ----
    Column {
      visible: !root.compact
      width: parent.width
      spacing: 2

      UI.CrispText {
        width: parent.width
        horizontalAlignment: Text.AlignHCenter
        text: (root.svc && root.svc.hasTrack) ? root.svc.trackTitle : "Nothing playing"
        role: "hero"
      }

      UI.CrispText {
        width: parent.width
        horizontalAlignment: Text.AlignHCenter
        text: (root.svc && root.svc.hasTrack) ? root.svc.trackArtist : "Open Library to play a track or playlist"
        role: "meta"
      }
    }

    Row {
      visible: root.compact
      width: parent.width
      spacing: 10

      UI.RoundedArt {
        visible: !root.compactWheel
        width: root.small ? 44 : 54
        height: width
        radius: 10
        source: root.svc ? root.svc.trackThumb : ""
      }

      Column {
        width: Math.max(80, parent.width - (root.compactWheel ? 0 : (root.small ? 54 : 64)))
        anchors.verticalCenter: parent.verticalCenter
        spacing: 2

        UI.CrispText {
          width: parent.width
          text: (root.svc && root.svc.hasTrack) ? root.svc.trackTitle : "Nothing playing"
          role: "title"
        }

        UI.CrispText {
          width: parent.width
          text: (root.svc && root.svc.hasTrack) ? root.svc.trackArtist : "Click Search to browse YouTube Music"
          role: "meta"
        }
      }
    }

    // ---- Transport, Scrub, Volume & Like/Dislike ----
    TransportControls {
      width: parent.width
      svc: root.svc
      compact: root.compact
      small: root.small
    }

    // ---- Footer quick-action strip (Library, Queue, Lyrics, EQ, Sleep, Output) ----
    Row {
      visible: !root.small
      anchors.horizontalCenter: parent.horizontalCenter
      spacing: 6

      UI.HitButton {
        glyph: "list"
        glyphSize: 15
        circular: true
        tooltip: "Library"
        onClicked: root.openLibraryRequested("library")
      }

      UI.HitButton {
        glyph: "queue"
        glyphSize: 15
        circular: true
        active: root.activeDrawer === "queue"
        tooltip: "Quick Queue"
        onClicked: root.toggleDrawer("queue")
      }

      UI.HitButton {
        glyph: "lyrics"
        glyphSize: 15
        circular: true
        tooltip: "Lyrics"
        onClicked: root.openLibraryRequested("lyrics")
      }

      UI.HitButton {
        glyph: "more"
        glyphSize: 15
        circular: true
        active: root.activeDrawer === "eq" || (!!root.svc && String(root.svc.setting("eqEnabled", false)) === "true")
        tooltip: "10-Band Equalizer"
        onClicked: root.toggleDrawer("eq")
      }

      UI.HitButton {
        glyph: "sleep"
        glyphSize: 15
        circular: true
        active: root.activeDrawer === "sleep" || (!!root.svc && (root.svc.sleepEndOfTrack || root.svc.sleepRemainingSec > 0))
        tooltip: "Sleep Timer"
        onClicked: root.toggleDrawer("sleep")
      }

      UI.HitButton {
        glyph: "output"
        glyphSize: 15
        circular: true
        active: root.activeDrawer === "output"
        tooltip: "PipeWire Audio Output"
        onClicked: root.toggleDrawer("output")
      }
    }

    // ---- Expandable Inline Drawers ----
    Drawers {
      width: parent.width
      svc: root.svc
      activeDrawer: root.activeDrawer
      onOpenFullQueueRequested: root.openLibraryRequested("queue")
    }
  }
}
