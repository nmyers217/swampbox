import QtQuick
import "../theme" as SwampTheme
import "../ui" as UI
import "../views" as Views

// Keyboard-first Library, Search, Queue, Lyrics, History, Detail, and Settings panel.
// Shares the unified GlassPopup surface and album-art ColorBloomBackdrop with MiniPlayer.
UI.GlassPopup {
  id: root

  property string initialTab: "library"
  property string initialSettingsSection: ""
  property string initialBrowseId: ""
  signal backToMiniRequested()

  property string tab: (initialTab && initialTab !== "search") ? initialTab : (initialTab === "search" ? "home" : "library")
  property var detailStack: []
  readonly property bool showingDetail: detailStack.length > 0
  property string _pendingSettingsSection: ""
  property string _pendingLibrarySection: ""
  property bool _pendingFocusSearch: false
  property string _pendingDetailId: ""

  function focusHomeSearch() {
    const v = homeLoader.view
    if (v && typeof v.focusSearch === "function") {
      v.focusSearch()
    } else {
      _pendingFocusSearch = true
    }
  }

  function setSettingsSection(sub) {
    if (!sub) return
    const v = settingsLoader.view
    if (v) v.section = sub
    else _pendingSettingsSection = sub
  }

  function loadLibrarySection(sub) {
    if (!sub) return
    const v = libraryViewLoader.view
    if (v && typeof v.loadSection === "function") {
      v.loadSection(sub, false)
    } else {
      _pendingLibrarySection = sub
    }
  }

  function openDetailItem(browseId) {
    if (!browseId) return
    const v = detailLoader.view
    if (v && typeof v.open === "function") {
      v.open(browseId)
    } else {
      _pendingDetailId = browseId
    }
  }

  cardWidth: 720
  cardHeight: 560
  focusTarget: keyRoot
  extraModalRoot: saveDialog
  paletteSurface: "library"
  hintShortcutSummary: showingDetail
    ? SwampTheme.Strings.t("hints.bar.detail")
    : (tab === "queue" ? SwampTheme.Strings.t("hints.bar.queue") : SwampTheme.Strings.t("hints.bar.library"))
  toastBottomMargin: 66
  onPaletteOpenLibrary: function(t, sub) {
    root.detailStack = []
    if (t === "search") {
      root.tab = "home"
      Qt.callLater(function() { root.focusHomeSearch() })
    } else {
      root.tab = t || "home"
      if (root.tab === "settings" && sub) root.setSettingsSection(sub)
      else if (root.tab === "library" && sub) root.loadLibrarySection(sub)
      keyRoot.forceActiveFocus()
    }
  }
  onPaletteOpenDetail: function(browseId) {
    root.openDetail(browseId)
    keyRoot.forceActiveFocus()
  }
  onPaletteOpenMini: root.backToMiniRequested()

  onOpenChanged: {
    if (!open) return
    detailStack = []
    if (initialBrowseId) {
      tab = "library"
      openDetail(initialBrowseId)
      Qt.callLater(function() { keyRoot.forceActiveFocus() })
    } else if (initialTab === "search") {
      tab = "home"
      Qt.callLater(function() { root.focusHomeSearch() })
    } else {
      if (initialTab) tab = initialTab
      if (tab === "settings" && initialSettingsSection) {
        root.setSettingsSection(initialSettingsSection)
      } else if (tab === "library" && initialSettingsSection) {
        root.loadLibrarySection(initialSettingsSection)
      }
      Qt.callLater(function() { keyRoot.forceActiveFocus() })
    }
  }

  function openDetail(browseId) {
    if (!browseId) return
    if (detailStack.length > 0 && detailStack[detailStack.length - 1] === browseId) {
      openDetailItem(browseId)
      return
    }
    detailStack = detailStack.concat([browseId])
    openDetailItem(browseId)
  }

  function popDetail() {
    if (detailStack.length <= 1) {
      detailStack = []
      return
    }
    const next = detailStack.slice(0, detailStack.length - 1)
    detailStack = next
    openDetailItem(next[next.length - 1])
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

  function activeView() {
    if (showingDetail) return detailLoader.item
    switch (tab) {
      case "home": return homeLoader.item
      case "library": return libraryViewLoader.item
      case "queue": return queueLoader.item
      case "lyrics": return lyricsLoader.item
      case "history": return historyLoader.item
      case "settings": return settingsLoader.item
      default: return null
    }
  }

  Item {
    id: keyRoot
    anchors.fill: parent
    focus: true

    // Fallback keys when no focused child control (HitButton, TextInput, ToggleSwitch, etc.) consumed them.
    Keys.onPressed: function(event) {
      if (root.handleOverlayKey(event, saveDialog.visible)) return
      const k = event.key
      const ctrl = !!(event.modifiers & Qt.ControlModifier)

      if (k === Qt.Key_Escape) {
        if (saveDialog.visible) { saveDialog.track = null; keyRoot.forceActiveFocus() }
        else if (root.showingDetail) { root.popDetail() }
        else { root.close() }
        event.accepted = true
        return
      }
      if (saveDialog.visible) return

      const tabKeys = [Qt.Key_1, Qt.Key_2, Qt.Key_3, Qt.Key_4, Qt.Key_5, Qt.Key_6]
      const tabNames = ["home", "library", "queue", "lyrics", "history", "settings"]
      const tabIdx = tabKeys.indexOf(k)
      const active = root.activeView()
      const v = (active && active.navTarget) ? active.navTarget : active

      if (k === Qt.Key_Slash || (ctrl && k === Qt.Key_F)) {
        root.detailStack = []
        root.tab = "home"
        root.focusHomeSearch()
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
        if (root.tab === "queue" && !root.showingDetail && queueLoader.view) {
          if (queueLoader.view.moveSelectedInQueue(k === Qt.Key_Down ? 1 : -1)) event.accepted = true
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
        if (root.tab === "queue" && !root.showingDetail && queueLoader.view && queueLoader.view.removeSelectedFromQueue()) {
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

      // ---- Active view body (lazy-loaded per tab so opening Settings/Library is instant) ----
      Item {
        width: parent.width
        height: Math.max(200, parent.height - 96)

        Loader {
          id: homeLoader
          anchors.fill: parent
          property bool visited: false
          readonly property bool isCurrent: root.open && !root.showingDetail && root.tab === "home"
          onIsCurrentChanged: if (isCurrent) visited = true
          active: visited || isCurrent
          visible: !root.showingDetail && root.tab === "home"
          sourceComponent: Views.HomeSearchView {
            svc: root.svc
            active: root.open && homeLoader.isCurrent
            onActivateItem: function(r) { root.handleActivateRow(r) }
            onOpenMore: function(id) { root.openDetail(id) }
            onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
            onReturnFocusRequested: keyRoot.forceActiveFocus()
          }
          readonly property var view: item
          onLoaded: {
            visited = true
            if (root._pendingFocusSearch && view && typeof view.focusSearch === "function") {
              root._pendingFocusSearch = false
              Qt.callLater(function() { if (homeLoader.view) homeLoader.view.focusSearch() })
            }
          }
        }

        Loader {
          id: libraryViewLoader
          anchors.fill: parent
          property bool visited: false
          readonly property bool isCurrent: root.open && !root.showingDetail && root.tab === "library"
          onIsCurrentChanged: if (isCurrent) visited = true
          active: visited || isCurrent
          visible: !root.showingDetail && root.tab === "library"
          readonly property var view: item
          sourceComponent: Views.LibraryView {
            svc: root.svc
            section: root._pendingLibrarySection || "playlists"
            active: root.open && libraryViewLoader.isCurrent
            onActivateItem: function(r) { root.handleActivateRow(r) }
            onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          }
          onLoaded: {
            visited = true
            if (root._pendingLibrarySection && view && typeof view.loadSection === "function") {
              const sec = root._pendingLibrarySection
              root._pendingLibrarySection = ""
              view.loadSection(sec, false)
            }
          }
        }

        Loader {
          id: queueLoader
          anchors.fill: parent
          property bool visited: false
          readonly property var view: item
          readonly property bool isCurrent: root.open && !root.showingDetail && root.tab === "queue"
          onIsCurrentChanged: if (isCurrent) visited = true
          active: visited || isCurrent
          visible: !root.showingDetail && root.tab === "queue"
          sourceComponent: Views.QueueView {
            svc: root.svc
            active: root.open && queueLoader.isCurrent
            onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          }
          onLoaded: visited = true
        }

        Loader {
          id: lyricsLoader
          anchors.fill: parent
          property bool visited: false
          readonly property bool isCurrent: root.open && !root.showingDetail && root.tab === "lyrics"
          onIsCurrentChanged: if (isCurrent) visited = true
          active: visited || isCurrent
          visible: !root.showingDetail && root.tab === "lyrics"
          sourceComponent: Views.LyricsView {
            svc: root.svc
            active: root.open && lyricsLoader.isCurrent
          }
          onLoaded: visited = true
        }

        Loader {
          id: historyLoader
          anchors.fill: parent
          property bool visited: false
          readonly property bool isCurrent: root.open && !root.showingDetail && root.tab === "history"
          onIsCurrentChanged: if (isCurrent) visited = true
          active: visited || isCurrent
          visible: !root.showingDetail && root.tab === "history"
          sourceComponent: Views.HistoryView {
            svc: root.svc
            active: root.open && historyLoader.isCurrent
            onActivateItem: function(r) { root.handleActivateRow(r) }
            onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          }
          onLoaded: visited = true
        }

        Loader {
          id: settingsLoader
          anchors.fill: parent
          property bool visited: false
          readonly property bool isCurrent: root.open && !root.showingDetail && root.tab === "settings"
          onIsCurrentChanged: if (isCurrent) visited = true
          active: visited || isCurrent
          visible: !root.showingDetail && root.tab === "settings"
          readonly property var view: item
          sourceComponent: Views.SettingsView {
            svc: root.svc
          }
          onLoaded: {
            visited = true
            if (root._pendingSettingsSection && view) {
              view.section = root._pendingSettingsSection
              root._pendingSettingsSection = ""
            }
          }
        }

        Loader {
          id: detailLoader
          anchors.fill: parent
          property bool visited: false
          onVisibleChanged: if (visible) visited = true
          active: visited || root.showingDetail
          visible: root.showingDetail
          readonly property var view: item
          sourceComponent: Views.DetailView {
            svc: root.svc
            onBackRequested: root.popDetail()
            onActivateItem: function(r) { root.handleActivateRow(r) }
            onOpenMore: function(id) { root.openDetail(id) }
            onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          }
          onLoaded: {
            visited = true
            if (root._pendingDetailId && view && typeof view.open === "function") {
              const id = root._pendingDetailId
              root._pendingDetailId = ""
              view.open(id)
            }
          }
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
  }
}
