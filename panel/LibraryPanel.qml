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

  onOpenChanged: {
    if (open) {
      if (initialTab) tab = initialTab
      detailStack = []
      if (svc) svc.positionObservers += 1
      Qt.callLater(function() { keyRoot.forceActiveFocus() })
    } else {
      if (svc) svc.positionObservers = Math.max(0, svc.positionObservers - 1)
    }
  }
  Component.onDestruction: {
    if (open && svc) svc.positionObservers = Math.max(0, svc.positionObservers - 1)
  }

  function openDetail(browseId) {
    if (!browseId) return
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

  function activeView() {
    if (showingDetail) return detailView
    switch (tab) {
      case "home": return homeView
      case "library": return libraryView
      case "queue": return queueView
      case "history": return historyView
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

    Keys.onPressed: function(event) {
      if (event.key === Qt.Key_Escape) {
        if (saveDialog.visible) { saveDialog.track = null }
        else if (root.showingDetail) { root.popDetail() }
        else { root.close() }
        event.accepted = true
        return
      }
      if (saveDialog.visible) return

      if (event.key === Qt.Key_Slash) {
        root.detailStack = []
        root.tab = "home"
        homeView.focusSearch()
        event.accepted = true
      } else if (event.key === Qt.Key_1) {
        root.detailStack = []; root.tab = "home"; event.accepted = true
      } else if (event.key === Qt.Key_2) {
        root.detailStack = []; root.tab = "library"; event.accepted = true
      } else if (event.key === Qt.Key_3) {
        root.detailStack = []; root.tab = "queue"; event.accepted = true
      } else if (event.key === Qt.Key_4) {
        root.detailStack = []; root.tab = "lyrics"; event.accepted = true
      } else if (event.key === Qt.Key_5) {
        root.detailStack = []; root.tab = "history"; event.accepted = true
      } else if (event.key === Qt.Key_6) {
        root.detailStack = []; root.tab = "settings"; event.accepted = true
      } else if (event.key === Qt.Key_Down || event.key === Qt.Key_J) {
        const v = root.activeView()
        if (v && typeof v.moveCursor === "function") { v.moveCursor(1); event.accepted = true }
      } else if (event.key === Qt.Key_Up || event.key === Qt.Key_K) {
        const v = root.activeView()
        if (v && typeof v.moveCursor === "function") { v.moveCursor(-1); event.accepted = true }
      } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
        const v = root.activeView()
        if (v && typeof v.activateCurrent === "function") { v.activateCurrent(); event.accepted = true }
      } else if (event.key === Qt.Key_Backspace && root.showingDetail) {
        root.popDetail()
        event.accepted = true
      } else if (event.key === Qt.Key_Space && root.svc) {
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
            tooltip: "Back to Mini-Player"
            onClicked: root.backToMiniRequested()
          }

          Repeater {
            model: [
              { key: "home", label: "Home", glyph: "search" },
              { key: "library", label: "Library", glyph: "list" },
              { key: "queue", label: "Queue", glyph: "queue" },
              { key: "lyrics", label: "Lyrics", glyph: "lyrics" },
              { key: "history", label: "History", glyph: "sleep" },
              { key: "settings", label: "Settings", glyph: "gear" }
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
          tooltip: "Close (Esc)"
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
          onPlayNextItem: function(it) { if (root.svc) root.svc.queueAdd({ videoId: it.videoId, mode: "next" }) }
          onAddToQueueItem: function(it) { if (root.svc) root.svc.queueAdd({ videoId: it.videoId, mode: "end" }) }
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          onRadioItem: function(it) { if (root.svc) root.svc.startRadio({ videoId: it.videoId }) }
        }

        Views.LibraryView {
          id: libraryView
          anchors.fill: parent
          visible: !root.showingDetail && root.tab === "library"
          active: root.open && visible
          svc: root.svc
          onActivateItem: function(r) { root.handleActivateRow(r) }
          onPlayNextItem: function(it) { if (root.svc) root.svc.queueAdd({ videoId: it.videoId, mode: "next" }) }
          onAddToQueueItem: function(it) { if (root.svc) root.svc.queueAdd({ videoId: it.videoId, mode: "end" }) }
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          onRadioItem: function(it) { if (root.svc) root.svc.startRadio({ videoId: it.videoId }) }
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
          onPlayNextItem: function(it) { if (root.svc) root.svc.queueAdd({ videoId: it.videoId, mode: "next" }) }
          onAddToQueueItem: function(it) { if (root.svc) root.svc.queueAdd({ videoId: it.videoId, mode: "end" }) }
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          onRadioItem: function(it) { if (root.svc) root.svc.startRadio({ videoId: it.videoId }) }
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
          onPlayNextItem: function(it) { if (root.svc) root.svc.queueAdd({ videoId: it.videoId, mode: "next" }) }
          onAddToQueueItem: function(it) { if (root.svc) root.svc.queueAdd({ videoId: it.videoId, mode: "end" }) }
          onSaveToPlaylistItem: function(it) { saveDialog.openFor(it) }
          onRadioItem: function(it) { if (root.svc) root.svc.startRadio({ videoId: it.videoId }) }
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
              text: (root.svc && root.svc.hasTrack) ? root.svc.trackTitle : "Nothing playing"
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
