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
  signal openLibraryTargetRequested(string tab, string subSection, string browseId)

  readonly property string playerSize: {
    const v = svc ? String(svc.setting("playerSize", "full")) : "full"
    return (v === "compact" || v === "small") ? v : "full"
  }
  readonly property string compactKind: (svc && String(svc.setting("compactKind", "small")) === "compact") ? "compact" : "small"
  readonly property bool compact: playerSize === "compact" || playerSize === "small"
  readonly property bool small: playerSize === "small"
  readonly property bool compactWheel: !!svc && String(svc.setting("compactWheel", false)) === "true"
  readonly property string artworkStyle: {
    const v = svc ? String(svc.setting("artwork", "dial")) : "dial"
    return (v === "flow" || v === "visualizer") ? v : "dial"
  }
  readonly property string visualizerStyle: {
    const v = svc ? String(svc.setting("visualizer", "spectrum")) : "spectrum"
    return (v === "waveform" || v === "radial" || v === "off") ? v : "spectrum"
  }
  readonly property string effectiveArtworkStyle: (artworkStyle === "visualizer" && visualizerStyle === "off") ? "dial" : artworkStyle
  readonly property bool showAmbientVisualizer: visualizerStyle !== "off" && (compact || effectiveArtworkStyle !== "visualizer")
  readonly property bool wantsVisualizer: open && visualizerStyle !== "off"
  property bool _countedVizObserver: false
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
  cardHeight: Math.max(Math.round(mainCol.implicitHeight + 28), commandPalette.opened ? 396 : 0)
  dismissOnEscape: false
  focusTarget: miniKeyRoot
  modalFocusRoot: commandPalette.opened ? commandPalette : (hintOverlay.active ? hintOverlay : null)

  onOpenChanged: {
    if (!open) {
      activeDrawer = ""
      commandPalette.closePalette()
      hintOverlay.closeHints()
      paletteToast.hide()
    } else {
      Qt.callLater(function() { miniKeyRoot.forceActiveFocus() })
    }
    if (svc) svc.positionObservers += open ? 1 : -1
  }
  onWantsVisualizerChanged: {
    if (!svc) return
    if (wantsVisualizer && !_countedVizObserver) {
      _countedVizObserver = true
      svc.visualizerObservers += 1
    } else if (!wantsVisualizer && _countedVizObserver) {
      _countedVizObserver = false
      svc.visualizerObservers = Math.max(0, svc.visualizerObservers - 1)
    }
  }
  Component.onDestruction: {
    if (open && svc) svc.positionObservers = Math.max(0, svc.positionObservers - 1)
    if (_countedVizObserver && svc) {
      _countedVizObserver = false
      svc.visualizerObservers = Math.max(0, svc.visualizerObservers - 1)
    }
  }

  function toggleSize() {
    if (!svc) return
    svc.saveSetting("playerSize", compact ? "full" : compactKind)
  }

  function toggleArtworkStyle() {
    if (!svc) return
    const cur = effectiveArtworkStyle
    const next = cur === "dial" ? "flow" : (cur === "flow" ? "visualizer" : "dial")
    if (next === "visualizer" && visualizerStyle === "off") {
      svc.writeSettings({ artwork: "visualizer", visualizer: "spectrum" })
    } else {
      svc.saveSetting("artwork", next)
    }
  }

  function cycleVisualizerStyle() {
    if (!svc) return
    const next = visualizerStyle === "spectrum" ? "waveform" : (visualizerStyle === "waveform" ? "radial" : "spectrum")
    svc.saveSetting("visualizer", next)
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

  // Subtle ambient audio visualizer behind the frosted glass card (works across Full, Compact & Small)
  AudioVisualizer {
    anchors.fill: parent
    visible: root.showAmbientVisualizer
    svc: root.svc
    variant: "ambient"
    mode: root.visualizerStyle
    calmMotion: root.calmMotionSetting
    cardRadius: 16
    focalY: root.compact ? -1 : 128
  }

  Item {
    id: miniKeyRoot
    anchors.fill: parent
    focus: true

    // Fallback keys when no focused child control (HitButton, LineSlider, etc.) consumed them.
    Keys.onPressed: function(event) {
      const k = event.key
      const ctrl = !!(event.modifiers & Qt.ControlModifier)

      if (k === Qt.Key_Escape) {
        if (commandPalette.opened) {
          commandPalette.closePalette()
        } else if (hintOverlay.active) {
          hintOverlay.closeHints()
        } else if (root.activeDrawer !== "") {
          root.activeDrawer = ""
          miniKeyRoot.forceActiveFocus()
        } else {
          root.close()
        }
        event.accepted = true
        return
      }

      if ((ctrl && k === Qt.Key_K) || k === Qt.Key_Colon) {
        if (hintOverlay.active) hintOverlay.closeHints()
        if (commandPalette.opened) commandPalette.closePalette()
        else commandPalette.openPalette()
        event.accepted = true
        return
      }

      if (commandPalette.opened) return

      if ((ctrl && k === Qt.Key_J) || (!ctrl && k === Qt.Key_F)) {
        if (hintOverlay.active) hintOverlay.closeHints()
        else hintOverlay.openHints()
        event.accepted = true
        return
      }

      if (hintOverlay.active) return

      if (k === Qt.Key_Slash || (ctrl && k === Qt.Key_F)) {
        root.openLibraryRequested("search")
        event.accepted = true
        return
      }

      if (!root.svc) return

      if (k === Qt.Key_Space) {
        root.svc.transport("toggle")
        event.accepted = true
      } else if (k === Qt.Key_Right) {
        if (root.svc.duration > 0) {
          root.svc.seek(Math.min(root.svc.duration, root.svc.livePosition + 5))
          event.accepted = true
        }
      } else if (k === Qt.Key_Left) {
        if (root.svc.duration > 0) {
          root.svc.seek(Math.max(0, root.svc.livePosition - 5))
          event.accepted = true
        }
      } else if (k === Qt.Key_Up) {
        root.svc.setVolume(Model.volumeAfter(root.svc.volume, 1))
        event.accepted = true
      } else if (k === Qt.Key_Down) {
        root.svc.setVolume(Model.volumeAfter(root.svc.volume, -1))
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
            ? SwampTheme.Strings.t("app.starting")
            : ((root.svc && root.svc.engine.status !== "ready")
              ? Model.engineLine(root.svc.engine, root.svc.account)
              : SwampTheme.Strings.t("app.name"))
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
          glyph: root.effectiveArtworkStyle === "dial" ? "grid" : (root.effectiveArtworkStyle === "flow" ? "design" : "radio")
          tooltip: root.effectiveArtworkStyle === "dial"
            ? SwampTheme.Strings.t("player.switchCoverFlow")
            : (root.effectiveArtworkStyle === "flow"
              ? SwampTheme.Strings.t("player.switchVisualizer")
              : SwampTheme.Strings.t("player.switchCdWheel"))
          onClicked: root.toggleArtworkStyle()
        }
        IconBtn {
          glyphSize: 14; glyph: root.compact ? "expand" : "shrink"
          tooltip: root.compact
            ? SwampTheme.Strings.t("player.expand")
            : SwampTheme.Strings.t("player.compact")
          onClicked: root.toggleSize()
        }
        IconBtn { glyphSize: 14; glyph: "search"; tooltip: SwampTheme.Strings.t("player.openLibrarySearch"); onClicked: root.openLibraryRequested("home") }
        IconBtn { glyphSize: 14; glyph: "gear"; tooltip: SwampTheme.Strings.t("nav.settings"); onClicked: root.openLibraryRequested("settings") }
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
            ? SwampTheme.Strings.t("app.starting")
            : ((!root.svc || !root.svc.engineReady)
              ? Model.engineLine(root.svc ? root.svc.engine : null, root.svc ? root.svc.account : null)
              : SwampTheme.Strings.t("player.signInBanner"))
          role: "caption"
          font.weight: Font.Bold
        }

        UI.HitButton {
          id: noticeBtn
          visible: !(root.svc && root.svc.startingDaemon && !root.svc.connected)
          anchors.verticalCenter: parent.verticalCenter
          label: (!root.svc || root.svc.engine.status === "stopped")
            ? SwampTheme.Strings.t("player.start")
            : SwampTheme.Strings.t("player.signIn")
          solid: true
          onClicked: {
            if (!root.svc) return
            if (root.svc.engine.status === "stopped") root.svc.startEngine()
            else root.svc.beginSignIn()
          }
        }
      }
    }

    // ---- Full-size showcase (CD Wheel, Cover Flow, OR Live Visualizer) ----
    Item {
      visible: !root.compact
      width: parent.width
      height: root.effectiveArtworkStyle === "flow" ? 204 : 212

      CdWheel {
        anchors.fill: parent
        visible: root.effectiveArtworkStyle === "dial"
        svc: root.svc
        compact: false
        calmMotion: root.calmMotionSetting
        progress: root.progress
        onSwitchStyleRequested: root.toggleArtworkStyle()
      }

      CoverFlow {
        anchors.fill: parent
        visible: root.effectiveArtworkStyle === "flow"
        svc: root.svc
        calmMotion: root.calmMotionSetting
        onSwitchStyleRequested: root.toggleArtworkStyle()
      }

      AudioVisualizer {
        anchors.fill: parent
        visible: root.effectiveArtworkStyle === "visualizer"
        svc: root.svc
        variant: "showcase"
        mode: root.visualizerStyle
        calmMotion: root.calmMotionSetting
        onCycleModeRequested: root.cycleVisualizerStyle()
        onSwitchShowcaseRequested: root.toggleArtworkStyle()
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
        text: (root.svc && root.svc.hasTrack) ? root.svc.trackTitle : SwampTheme.Strings.t("player.nothingPlaying")
        role: "hero"
      }

      UI.CrispText {
        width: parent.width
        horizontalAlignment: Text.AlignHCenter
        text: (root.svc && root.svc.hasTrack) ? root.svc.trackArtist : SwampTheme.Strings.t("player.openLibraryHint")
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
          text: (root.svc && root.svc.hasTrack) ? root.svc.trackTitle : SwampTheme.Strings.t("player.nothingPlaying")
          role: "title"
        }

        UI.CrispText {
          width: parent.width
          text: (root.svc && root.svc.hasTrack) ? root.svc.trackArtist : SwampTheme.Strings.t("player.searchHint")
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

      IconBtn { glyph: "list"; tooltip: SwampTheme.Strings.t("nav.library"); onClicked: root.openLibraryRequested("library") }
      IconBtn { glyph: "queue"; active: root.activeDrawer === "queue"; tooltip: SwampTheme.Strings.t("player.quickQueue"); onClicked: root.toggleDrawer("queue") }
      IconBtn { glyph: "lyrics"; tooltip: SwampTheme.Strings.t("nav.lyrics"); onClicked: root.openLibraryRequested("lyrics") }
      IconBtn {
        glyph: "more"
        active: root.activeDrawer === "eq" || (!!root.svc && String(root.svc.setting("eqEnabled", false)) === "true")
        tooltip: SwampTheme.Strings.t("player.equalizer")
        onClicked: root.toggleDrawer("eq")
      }
      IconBtn {
        glyph: "sleep"
        active: root.activeDrawer === "sleep" || (!!root.svc && (root.svc.sleepEndOfTrack || root.svc.sleepRemainingSec > 0))
        tooltip: SwampTheme.Strings.t("player.sleepTimer")
        onClicked: root.toggleDrawer("sleep")
      }
      IconBtn { glyph: "output"; active: root.activeDrawer === "output"; tooltip: SwampTheme.Strings.t("player.pipewireOutput"); onClicked: root.toggleDrawer("output") }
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

    // ---- Command Palette overlay (Ctrl+K or :) ----
    UI.CommandPalette {
      id: commandPalette
      anchors.fill: parent
      svc: root.svc
      surface: "mini"
      activeDrawer: root.activeDrawer
      onOpenLibraryRequested: function(tab, sub) { root.openLibraryTargetRequested(tab, sub, "") }
      onOpenDetailRequested: function(browseId) { root.openLibraryTargetRequested("library", "", browseId) }
      onToggleDrawerRequested: function(drawer) { root.toggleDrawer(drawer) }
      onFeedback: function(msg) { paletteToast.show(msg) }
      onClosed: miniKeyRoot.forceActiveFocus()
    }

    UI.HintOverlay {
      id: hintOverlay
      anchors.fill: parent
      targetRoot: miniKeyRoot
      shortcutSummary: SwampTheme.Strings.t("hints.bar.mini")
      onClosed: miniKeyRoot.forceActiveFocus()
    }

    UI.ToastPill {
      id: paletteToast
      anchors.horizontalCenter: parent.horizontalCenter
      anchors.bottom: parent.bottom
      anchors.bottomMargin: 12
    }
  }
}
