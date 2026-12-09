import QtQuick
import "../player" as Player
import "../theme" as SwampTheme
import "../ui" as UI
import "../views" as Views

// Keyboard-first Library, Search, Queue, Lyrics, History, Detail, and Settings panel.
// Shares the unified GlassPopup surface and album-art ColorBloomBackdrop with MiniPlayer.
UI.GlassPopup {
  id: root

  property var svc: null
  property string initialTab: "library"
  property string initialSettingsSection: ""
  property string initialBrowseId: ""
  signal backToMiniRequested()

  property string tab: "library"
  property var detailStack: []
  readonly property bool showingDetail: detailStack.length > 0

  readonly property bool albumColors: !svc || String(svc.setting("albumColors", true)) !== "false"
  readonly property bool compositorBlur: !!svc && !!svc.glass && svc.glass.compositor
  readonly property bool calmMotionSetting: !!svc && String(svc.setting("motion", "full")) === "reduced"

  calmMotion: calmMotionSetting
  cardWidth: 720
  cardHeight: 560
  dismissOnEscape: false
  focusTarget: keyRoot
  modalFocusRoot: commandPalette.opened ? commandPalette : (hintOverlay.active ? hintOverlay : saveDialog)

  onOpenChanged: {
    if (open) {
      detailStack = []
      if (initialBrowseId) {
        tab = "library"
        openDetail(initialBrowseId)
        Qt.callLater(function() { keyRoot.forceActiveFocus() })
      } else if (initialTab === "search") {
        tab = "home"
        Qt.callLater(function() { homeView.focusSearch() })
      } else {
        if (initialTab) tab = initialTab
        if (tab === "settings" && initialSettingsSection) {
          settingsView.section = initialSettingsSection
        } else if (tab === "library" && initialSettingsSection) {
          libraryView.loadSection(initialSettingsSection, false)
        }
        Qt.callLater(function() { keyRoot.forceActiveFocus() })
      }
      if (svc) svc.positionObservers += 1
    } else {
      commandPalette.closePalette()
      hintOverlay.closeHints()
      paletteToast.hide()
      if (svc) svc.positionObservers = Math.max(0, svc.positionObservers - 1)
    }
  }
  Component.onDestruction: {
    if (open && svc) svc.positionObservers = Math.max(0, svc.positionObservers - 1)
  }

  function openDetail(browseId) {
    if (!browseId) return
    if (detailStack.length > 0 && detailStack[detailStack.length - 1] === browseId) {
      detailView.open(browseId)
      return
    }
    detailStack = detailStack.concat([browseId])
    detailView.open(browseId)
  }

  function popDetail() {
    if (detailStack.length <= 1) {
      detailStack = []
      return
    }
    const next = detailStack.slice(0, detailStack.length - 1)
    detailStack = next
    detailView.open(next[next.length - 1])
  }

  function handleActivateRow(row) {
    if (!row || !row.item || !svc) return
    const item = row.item
    if (item.browseId && !item.videoId) {
      openDetail(item.browseId)
      return
    }
    if (item.videoId) {
      const args = { videoId: item.videoId }
      if (item.playlistId) args.playlistId = item.playlistId
      if (item.params) args.params = item.params
      svc.playItem(args)
    }
  }

  function queueAdd(it, mode) { if (svc) svc.queueAdd({ videoId: it.videoId, mode: mode }) }
  function startRadio(it) { if (svc) svc.startRadio({ videoId: it.videoId }) }

  function activeView() {
    if (showingDetail) return detailView
    switch (tab) {
      case "home": return homeView
      case "library": return libraryView
      case "queue": return queueView
      case "lyrics": return lyricsView
      case "history": return historyView
      case "settings": return settingsView
      default: return null
    }
  }

  Player.ColorBloomBackdrop {
    anchors.fill: parent
    artworkSource: root.svc ? root.svc.trackThumb : ""
    albumColors: root.albumColors
    compositorBlur: root.compositorBlur
    calmMotion: root.calmMotionSetting
    radius: 16
  }

  Item {
    id: keyRoot
    anchors.fill: parent
    focus: true

    // Fallback keys when no focused child control (HitButton, TextInput, ToggleSwitch, etc.) consumed them.
    Keys.onPressed: function(event) {
      const k = event.key
      const ctrl = !!(event.modifiers & Qt.ControlModifier)

      if (k === Qt.Key_Escape) {
        if (commandPalette.opened) { commandPalette.closePalette() }
        else if (hintOverlay.active) { hintOverlay.closeHints() }
        else if (saveDialog.visible) { saveDialog.track = null; keyRoot.forceActiveFocus() }
        else if (root.showingDetail) { root.popDetail() }
        else { root.close() }
        event.accepted = true
        return
      }
      if (saveDialog.visible) return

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

      const tabKeys = [Qt.Key_1, Qt.Key_2, Qt.Key_3, Qt.Key_4, Qt.Key_5, Qt.Key_6]
      const tabNames = ["home", "library", "queue", "lyrics", "history", "settings"]
      const tabIdx = tabKeys.indexOf(k)
      const v = root.activeView()

      if (k === Qt.Key_Slash || (ctrl && k === Qt.Key_F)) {
        root.detailStack = []
        root.tab = "home"
        homeView.focusSearch()
        event.accepted = true
      } else if (tabIdx >= 0) {
        root.detailStack = []
        root.tab = tabNames[tabIdx]
        keyRoot.forceActiveFocus()
        event.accepted = true
      } else if (k === Qt.Key_Backspace && root.showingDetail) {
        root.popDetail()
        event.accepted = true
      } else if (ctrl && (k === Qt.Key_Up || k === Qt.Key_Down)) {
        if (root.tab === "queue" && !root.showingDetail) {
          if (queueView.moveSelectedInQueue(k === Qt.Key_Down ? 1 : -1)) event.accepted = true
        }
      } else if (k === Qt.Key_Down || k === Qt.Key_J || k === Qt.Key_Up || k === Qt.Key_K) {
        const delta = (k === Qt.Key_Down || k === Qt.Key_J) ? 1 : -1
        if (v && typeof v.moveCursor === "function") { v.moveCursor(delta); event.accepted = true }
      } else if (k === Qt.Key_PageDown) {
        if (v && typeof v.moveCursor === "function") { v.moveCursor(8); event.accepted = true }
      } else if (k === Qt.Key_PageUp) {
        if (v && typeof v.moveCursor === "function") { v.moveCursor(-8); event.accepted = true }
      } else if (k === Qt.Key_Home || k === Qt.Key_End) {
        if (v && typeof v.jumpEdge === "function") { v.jumpEdge(k === Qt.Key_End); event.accepted = true }
      } else if (k === Qt.Key_Left || k === Qt.Key_Right) {
        const delta = k === Qt.Key_Right ? 1 : -1
        if (v && typeof v.moveHorizontal === "function" && v.moveHorizontal(delta)) {
          event.accepted = true
        }
      } else if (k === Qt.Key_Return || k === Qt.Key_Enter) {
        if (v && typeof v.activateCurrent === "function") { v.activateCurrent(); event.accepted = true }
      } else if (k === Qt.Key_Delete) {
        if (root.tab === "queue" && !root.showingDetail && queueView.removeSelectedFromQueue()) {
          event.accepted = true
        }
      } else if (k === Qt.Key_Space && root.svc) {
        root.svc.transport("toggle")
        event.accepted = true
      }
    }

    Column {
      anchors.fill: parent
      anchors.margins: 14
      spacing: 10

      // ---- Top navigation header ----
      Item {
        width: parent.width
        height: 32

        Row {
          anchors.left: parent.left
          anchors.verticalCenter: parent.verticalCenter
          spacing: 4

          UI.HitButton {
            glyph: "back"
            glyphSize: 14
            circular: true
            tooltip: SwampTheme.Strings.t("nav.backToMini")
            onClicked: root.backToMiniRequested()
          }

          Repeater {
            model: [
              { key: "home", label: SwampTheme.Strings.t("nav.home"), glyph: "search" },
              { key: "library", label: SwampTheme.Strings.t("nav.library"), glyph: "list" },
              { key: "queue", label: SwampTheme.Strings.t("nav.queue"), glyph: "queue" },
              { key: "lyrics", label: SwampTheme.Strings.t("nav.lyrics"), glyph: "lyrics" },
              { key: "history", label: SwampTheme.Strings.t("nav.history"), glyph: "sleep" },
              { key: "settings", label: SwampTheme.Strings.t("nav.settings"), glyph: "gear" }
            ]
            delegate: UI.HitButton {
              required property var modelData
              glyph: modelData.glyph
              label: modelData.label
              glyphSize: 13
              active: !root.showingDetail && root.tab === modelData.key
              solid: !root.showingDetail && root.tab === modelData.key
              onClicked: {
                root.detailStack = []
                root.tab = modelData.key
              }
            }
          }
        }

        UI.HitButton {
          anchors.right: parent.right
          anchors.verticalCenter: parent.verticalCenter
          glyph: "close"
          glyphSize: 14
          circular: true
          tooltip: SwampTheme.Strings.t("nav.closeEsc")
          onClicked: root.close()
        }
      }

      // ---- Active view body ----
      Item {
        width: parent.width
        height: Math.max(200, parent.height - 96)

        Views.HomeSearchView {
          id: homeView
          anchors.fill: parent
          visible: !root.showingDetail && root.tab === "home"
          active: root.open && visible
          svc: root.svc
          onActivateItem: function(r) { root.handleActivateRow(r) }
          onOpenMore: function(id) { root.openDetail(id) }
          onPlayNextItem: function(it) { root.queueAdd(it, "next") }
          onAddToQueueItem: function(it) { root.queueAdd(it, "end") }
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          onRadioItem: function(it) { root.startRadio(it) }
          onReturnFocusRequested: keyRoot.forceActiveFocus()
        }

        Views.LibraryView {
          id: libraryView
          anchors.fill: parent
          visible: !root.showingDetail && root.tab === "library"
          active: root.open && visible
          svc: root.svc
          onActivateItem: function(r) { root.handleActivateRow(r) }
          onPlayNextItem: function(it) { root.queueAdd(it, "next") }
          onAddToQueueItem: function(it) { root.queueAdd(it, "end") }
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          onRadioItem: function(it) { root.startRadio(it) }
        }

        Views.QueueView {
          id: queueView
          anchors.fill: parent
          visible: !root.showingDetail && root.tab === "queue"
          active: root.open && visible
          svc: root.svc
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
        }

        Views.LyricsView {
          id: lyricsView
          anchors.fill: parent
          visible: !root.showingDetail && root.tab === "lyrics"
          active: root.open && visible
          svc: root.svc
        }

        Views.HistoryView {
          id: historyView
          anchors.fill: parent
          visible: !root.showingDetail && root.tab === "history"
          active: root.open && visible
          svc: root.svc
          onActivateItem: function(r) { root.handleActivateRow(r) }
          onPlayNextItem: function(it) { root.queueAdd(it, "next") }
          onAddToQueueItem: function(it) { root.queueAdd(it, "end") }
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          onRadioItem: function(it) { root.startRadio(it) }
        }

        Views.SettingsView {
          id: settingsView
          anchors.fill: parent
          visible: !root.showingDetail && root.tab === "settings"
          svc: root.svc
        }

        Views.DetailView {
          id: detailView
          anchors.fill: parent
          visible: root.showingDetail
          svc: root.svc
          onBackRequested: root.popDetail()
          onActivateItem: function(r) { root.handleActivateRow(r) }
          onOpenMore: function(id) { root.openDetail(id) }
          onPlayNextItem: function(it) { root.queueAdd(it, "next") }
          onAddToQueueItem: function(it) { root.queueAdd(it, "end") }
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          onRadioItem: function(it) { root.startRadio(it) }
        }
      }

      // ---- Persistent compact Now Playing footer strip ----
      Rectangle {
        width: parent.width
        height: 46
        radius: 10
        color: SwampTheme.Palette.fill
        border.width: 1
        border.color: SwampTheme.Palette.hairline

        // Thin progress line along the top edge
        Rectangle {
          anchors.top: parent.top
          anchors.left: parent.left
          anchors.leftMargin: 6
          height: 2
          radius: 1
          width: Math.max(0, (parent.width - 12) * ((root.svc && root.svc.duration > 0) ? Math.min(1, root.svc.livePosition / root.svc.duration) : 0))
          color: SwampTheme.Palette.accent
        }

        Row {
          anchors.fill: parent
          anchors.leftMargin: 8
          anchors.rightMargin: 8
          spacing: 10

          UI.RoundedArt {
            width: 32
            height: 32
            radius: 6
            anchors.verticalCenter: parent.verticalCenter
            source: root.svc ? root.svc.trackThumb : ""
          }

          Column {
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(120, parent.width - 210)
            spacing: 1

            UI.CrispText {
              width: parent.width
              text: (root.svc && root.svc.hasTrack) ? root.svc.trackTitle : SwampTheme.Strings.t("player.nothingPlaying")
              role: "body"
              font.weight: Font.Bold
            }
            UI.CrispText {
              width: parent.width
              text: (root.svc && root.svc.hasTrack) ? root.svc.trackArtist : ""
              role: "caption"
            }
          }

          Row {
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            UI.HitButton {
              glyph: (root.svc && root.svc.likeStatus === "LIKE") ? "heart-fill" : "heart"
              glyphSize: 14
              circular: true
              active: !!root.svc && root.svc.likeStatus === "LIKE"
              onClicked: if (root.svc) root.svc.toggleLike()
            }
            UI.HitButton {
              glyph: "previous"
              glyphSize: 14
              circular: true
              onClicked: if (root.svc) root.svc.transport("previous")
            }
            UI.HitButton {
              glyph: (root.svc && root.svc.playing) ? "pause" : "play"
              glyphSize: 15
              circular: true
              solid: true
              onClicked: if (root.svc) root.svc.transport(root.svc.playing ? "pause" : "play")
            }
            UI.HitButton {
              glyph: "next"
              glyphSize: 14
              circular: true
              onClicked: if (root.svc) root.svc.transport("next")
            }
          }
        }
      }
    }

    // Modal Save-to-Playlist dialog
    Views.SaveListDialog {
      id: saveDialog
      anchors.fill: parent
      svc: root.svc
      onClosed: keyRoot.forceActiveFocus()
    }

    // Command Palette overlay (Ctrl+K or :)
    UI.CommandPalette {
      id: commandPalette
      anchors.fill: parent
      svc: root.svc
      surface: "library"
      onOpenLibraryRequested: function(tab, sub) {
        root.detailStack = []
        if (tab === "search") {
          root.tab = "home"
          Qt.callLater(function() { homeView.focusSearch() })
        } else {
          root.tab = tab || "home"
          if (root.tab === "settings" && sub) settingsView.section = sub
          else if (root.tab === "library" && sub) libraryView.loadSection(sub, false)
          keyRoot.forceActiveFocus()
        }
      }
      onOpenDetailRequested: function(browseId) {
        root.openDetail(browseId)
        keyRoot.forceActiveFocus()
      }
      onOpenMiniRequested: root.backToMiniRequested()
      onFeedback: function(msg) { paletteToast.show(msg) }
      onClosed: keyRoot.forceActiveFocus()
    }

    UI.HintOverlay {
      id: hintOverlay
      anchors.fill: parent
      targetRoot: keyRoot
      shortcutSummary: root.showingDetail
        ? SwampTheme.Strings.t("hints.bar.detail")
        : (root.tab === "queue"
          ? SwampTheme.Strings.t("hints.bar.queue")
          : SwampTheme.Strings.t("hints.bar.library"))
      onClosed: keyRoot.forceActiveFocus()
    }

    UI.ToastPill {
      id: paletteToast
      anchors.horizontalCenter: parent.horizontalCenter
      anchors.bottom: parent.bottom
      anchors.bottomMargin: 66
    }
  }
}
