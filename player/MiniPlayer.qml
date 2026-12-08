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

  readonly property real progress: (svc && svc.duration > 0) ? Math.min(1, svc.livePosition / svc.duration) : 0
  property string activeDrawer: ""

  component IconBtn: UI.HitButton {
    glyphSize: 15
    circular: true
  }

  calmMotion: calmMotionSetting
  cardWidth: small ? 324 : 364
  cardHeight: Math.round(mainCol.implicitHeight + 28)
  dismissOnEscape: false
  focusTarget: miniKeyRoot

  onOpenChanged: {
    if (!open) activeDrawer = ""
    else Qt.callLater(function() { miniKeyRoot.forceActiveFocus() })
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

  Item {
    id: miniKeyRoot
    anchors.fill: parent
    focus: true

    Keys.onPressed: function(event) {
      const k = event.key
      const shift = !!(event.modifiers & Qt.ShiftModifier)

      if (k === Qt.Key_Escape) {
        if (root.activeDrawer !== "") root.activeDrawer = ""
        else root.close()
        event.accepted = true
        return
      }

      // Let the open inline drawer consume directional / Enter / preset keys first.
      if (root.activeDrawer !== "" && drawers.handleKey(event)) {
        event.accepted = true
        return
      }

      // Quick Library Panel tab jumps (1-6, /, G)
      const tabKeys = [Qt.Key_1, Qt.Key_2, Qt.Key_3, Qt.Key_4, Qt.Key_5, Qt.Key_6]
      const tabNames = ["home", "library", "queue", "lyrics", "history", "settings"]
      const tabIdx = tabKeys.indexOf(k)
      if (k === Qt.Key_Slash) {
        root.openLibraryRequested("search")
        event.accepted = true
        return
      }
      if (tabIdx >= 0) {
        root.openLibraryRequested(tabNames[tabIdx])
        event.accepted = true
        return
      }
      if (k === Qt.Key_G) {
        root.openLibraryRequested("library")
        event.accepted = true
        return
      }

      // Inline drawers & view toggles
      if (k === Qt.Key_Q) {
        if (shift) root.openLibraryRequested("queue")
        else root.toggleDrawer("queue")
        event.accepted = true
        return
      }
      if (k === Qt.Key_E) { root.toggleDrawer("eq"); event.accepted = true; return }
      if (k === Qt.Key_T) { root.toggleDrawer("sleep"); event.accepted = true; return }
      if (k === Qt.Key_O) { root.toggleDrawer("output"); event.accepted = true; return }
      if (k === Qt.Key_V) { root.toggleArtworkStyle(); event.accepted = true; return }
      if (k === Qt.Key_C) { root.toggleSize(); event.accepted = true; return }

      if (!root.svc) return

      // Playback, seek, volume, like/dislike, repeat, shuffle
      if (k === Qt.Key_Space || k === Qt.Key_K) {
        root.svc.transport("toggle")
        event.accepted = true
      } else if (k === Qt.Key_N || (shift && k === Qt.Key_Right)) {
        root.svc.transport("next")
        event.accepted = true
      } else if (k === Qt.Key_P || (shift && k === Qt.Key_Left)) {
        root.svc.transport("previous")
        event.accepted = true
      } else if (k === Qt.Key_Right || k === Qt.Key_L) {
        if (root.svc.duration > 0) {
          root.svc.seek(Math.min(root.svc.duration, root.svc.livePosition + 5))
          event.accepted = true
        }
      } else if (k === Qt.Key_Left || k === Qt.Key_H) {
        if (root.svc.duration > 0) {
          root.svc.seek(Math.max(0, root.svc.livePosition - 5))
          event.accepted = true
        }
      } else if (k === Qt.Key_Up || k === Qt.Key_Plus || k === Qt.Key_Equal) {
        root.svc.setVolume(Model.volumeAfter(root.svc.volume, 1))
        event.accepted = true
      } else if (k === Qt.Key_Down || k === Qt.Key_Minus) {
        root.svc.setVolume(Model.volumeAfter(root.svc.volume, -1))
        event.accepted = true
      } else if (k === Qt.Key_M) {
        root.svc.setMuted(!root.svc.muted)
        event.accepted = true
      } else if (k === Qt.Key_F) {
        root.svc.toggleLike()
        event.accepted = true
      } else if (k === Qt.Key_D) {
        root.svc.toggleDislike()
        event.accepted = true
      } else if (k === Qt.Key_R) {
        root.svc.cycleRepeat()
        event.accepted = true
      } else if (k === Qt.Key_S) {
        root.svc.toggleShuffle()
        event.accepted = true
      }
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

        IconBtn {
          visible: !root.compact; glyphSize: 14
          glyph: root.artworkStyle === "dial" ? "grid" : "radio"
          tooltip: root.artworkStyle === "dial" ? "Switch to Cover Flow" : "Switch to CD Wheel"
          onClicked: root.toggleArtworkStyle()
        }
        IconBtn {
          glyphSize: 14; glyph: root.compact ? "expand" : "shrink"
          tooltip: root.compact ? "Expand player" : "Compact player"
          onClicked: root.toggleSize()
        }
        IconBtn { glyphSize: 14; glyph: "search"; tooltip: "Open Library & Search"; onClicked: root.openLibraryRequested("home") }
        IconBtn { glyphSize: 14; glyph: "gear"; tooltip: "Settings"; onClicked: root.openLibraryRequested("settings") }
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
        progress: root.progress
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
      progress: root.progress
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

      IconBtn { glyph: "list"; tooltip: "Library"; onClicked: root.openLibraryRequested("library") }
      IconBtn { glyph: "queue"; active: root.activeDrawer === "queue"; tooltip: "Quick Queue"; onClicked: root.toggleDrawer("queue") }
      IconBtn { glyph: "lyrics"; tooltip: "Lyrics"; onClicked: root.openLibraryRequested("lyrics") }
      IconBtn {
        glyph: "more"
        active: root.activeDrawer === "eq" || (!!root.svc && String(root.svc.setting("eqEnabled", false)) === "true")
        tooltip: "10-Band Equalizer"
        onClicked: root.toggleDrawer("eq")
      }
      IconBtn {
        glyph: "sleep"
        active: root.activeDrawer === "sleep" || (!!root.svc && (root.svc.sleepEndOfTrack || root.svc.sleepRemainingSec > 0))
        tooltip: "Sleep Timer"
        onClicked: root.toggleDrawer("sleep")
      }
      IconBtn { glyph: "output"; active: root.activeDrawer === "output"; tooltip: "PipeWire Audio Output"; onClicked: root.toggleDrawer("output") }
    }

    // ---- Expandable Inline Drawers ----
    Drawers {
      id: drawers
      width: parent.width
      svc: root.svc
      activeDrawer: root.activeDrawer
      onOpenFullQueueRequested: root.openLibraryRequested("queue")
    }
  }
  }
}
