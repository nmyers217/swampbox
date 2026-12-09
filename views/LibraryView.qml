import QtQuick
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Full Library view: Playlists, Liked Songs, Albums, and Artists with Grid/List toggle.
Item {
  id: root

  property var svc: null
  property bool active: false

  signal activateItem(var row)
  signal saveToPlaylistItem(var item)

  property string section: "playlists"
  property bool gridMode: true
  property bool loading: false
  property var cache: ({})
  property var currentData: null

  readonly property alias navTarget: rowList
  readonly property bool likedPinned: !!svc && svc.isCollectionPinned("liked")
  readonly property var likedPinInfo: likedPinned && svc ? svc.offlineCollection("liked") : null
  readonly property bool showSignedOutPrompt: section !== "offline" && (!svc || !svc.signedIn)

  function refreshCurrent() {
    if (section === "offline") {
      if (svc) svc.refreshOffline()
      return
    }
    loadSection(section, true)
  }

  readonly property var computedRows: {
    if (showSignedOutPrompt) return []
    if (section === "offline") {
      return svc ? Model.offlineRows(
        svc.offline,
        SwampTheme.Strings.t("offline.collectionsHeader"),
        SwampTheme.Strings.t("offline.tracksHeader"),
        function(c) {
          return SwampTheme.Strings.t("offline.collectionProgress")
            .arg(Number(c.cachedCount) || 0)
            .arg(Number(c.totalCount) || 0)
            .arg(Model.formatBytes(c.sizeBytes || 0))
        }
      ) : []
    }
    if (!currentData) return []
    if (section === "songs") return Model.trackRows(currentData.tracks || [])
    const secs = currentData.sections || []
    return gridMode ? Model.gridRows(secs) : Model.sectionRows(secs)
  }

  function loadSection(sec, force) {
    section = sec
    if (sec === "offline") {
      loading = false
      if (svc && force) svc.refreshOffline()
      return
    }
    if (!svc || !svc.engineReady || !svc.signedIn) return
    if (!force && cache[sec]) {
      currentData = cache[sec]
      return
    }
    loading = true
    svc.fetchLibrary(sec, function(ok, data) {
      root.loading = false
      if (ok && data) {
        const nextCache = Object.assign({}, root.cache)
        nextCache[sec] = data
        root.cache = nextCache
        if (sec === "playlists" && root.svc) root.svc.adoptPlaylists(data)
        if (root.section === sec) root.currentData = data
      }
    })
  }

  onActiveChanged: {
    if (active && !currentData) loadSection(section, false)
  }
  Component.onCompleted: {
    if (active && !currentData) loadSection(section, false)
  }

  Connections {
    target: root.svc
    function onAccountKeyChanged() {
      root.cache = ({})
      root.currentData = null
      if (root.active && root.svc && root.svc.signedIn && root.svc.engineReady) root.loadSection(root.section, true)
    }
    function onEngineReadyChanged() {
      if (root.active && root.svc && root.svc.engineReady && root.svc.signedIn && !root.currentData) {
        root.loadSection(root.section, false)
      }
    }
  }

  Column {
    anchors.fill: parent
    spacing: 8

    Item {
      width: parent.width
      height: 30

      Row {
        anchors.left: parent.left
        anchors.verticalCenter: parent.verticalCenter
        spacing: 6

        Repeater {
          model: [
            { key: "playlists", label: SwampTheme.Strings.t("library.tab.playlists") },
            { key: "songs", label: SwampTheme.Strings.t("library.tab.songs") },
            { key: "albums", label: SwampTheme.Strings.t("library.tab.albums") },
            { key: "artists", label: SwampTheme.Strings.t("library.tab.artists") },
            {
              key: "offline",
              label: (root.svc && root.svc.offlineTrackCount > 0)
                ? SwampTheme.Strings.t("library.tab.offline") + " (" + root.svc.offlineTrackCount + ")"
                : SwampTheme.Strings.t("library.tab.offline")
            }
          ]
          delegate: UI.HitButton {
            required property var modelData
            label: modelData.label
            active: root.section === modelData.key
            solid: root.section === modelData.key
            onClicked: root.loadSection(modelData.key, false)
          }
        }
      }

      Row {
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        spacing: 4

        UI.HitButton {
          visible: root.section === "songs" && !!root.svc && root.svc.signedIn
          glyph: root.likedPinned ? "check" : "download"
          glyphSize: 13
          active: root.likedPinned
          label: {
            if (!root.likedPinned) return SwampTheme.Strings.t("offline.pinLiked")
            const c = root.likedPinInfo ? (Number(root.likedPinInfo.cachedCount) || 0) : 0
            const tot = root.likedPinInfo ? (Number(root.likedPinInfo.totalCount) || 0) : 0
            return SwampTheme.Strings.t("offline.likedPinned").arg(c).arg(tot)
          }
          onClicked: {
            if (!root.svc) return
            if (root.likedPinned) {
              root.svc.unpinCollection("liked")
            } else {
              const tracks = (root.currentData && Array.isArray(root.currentData.tracks)) ? root.currentData.tracks : []
              root.svc.pinCollection({
                collectionId: "liked",
                kind: "liked",
                title: SwampTheme.Strings.t("library.tab.songs"),
                playlistId: "LM",
                tracks: tracks
              })
            }
          }
        }

        UI.HitButton {
          visible: root.section !== "songs" && root.section !== "offline" && !!root.svc && root.svc.signedIn
          glyph: root.gridMode ? "list" : "grid"
          glyphSize: 14
          circular: true
          tooltip: root.gridMode
            ? SwampTheme.Strings.t("library.listView")
            : SwampTheme.Strings.t("library.gridView")
          onClicked: root.gridMode = !root.gridMode
        }

        UI.HitButton {
          visible: root.section === "offline" || (!!root.svc && root.svc.signedIn)
          glyph: "forward"
          glyphSize: 14
          circular: true
          tooltip: SwampTheme.Strings.t("library.refresh")
          onClicked: root.refreshCurrent()
        }
      }
    }

    // Offline summary & controls bar
    Rectangle {
      id: offlineBar
      visible: root.section === "offline" && !!root.svc && (root.svc.offlineTrackCount > 0 || root.svc.offlineDownloading || !!root.svc.offline.lastError)
      width: parent.width
      height: 40
      radius: 10
      color: SwampTheme.Palette.fill
      border.width: 1
      border.color: SwampTheme.Palette.hairline

      Row {
        anchors.left: parent.left
        anchors.leftMargin: 10
        anchors.verticalCenter: parent.verticalCenter
        spacing: 8

        UI.HitButton {
          visible: !!root.svc && root.svc.offlineTrackCount > 0
          glyph: "play"
          glyphSize: 13
          label: SwampTheme.Strings.t("offline.playAll")
          solid: true
          onClicked: if (root.svc) root.svc.playOffline("", "", false)
        }

        UI.HitButton {
          visible: !!root.svc && root.svc.offlineTrackCount > 1
          glyph: "shuffle"
          glyphSize: 13
          label: SwampTheme.Strings.t("transport.shuffle")
          onClicked: if (root.svc) root.svc.playOffline("", "", true)
        }
      }

      Row {
        anchors.right: parent.right
        anchors.rightMargin: 12
        anchors.verticalCenter: parent.verticalCenter
        spacing: 8

        UI.ProgressRing {
          loading: true
          visible: !!root.svc && root.svc.offlineDownloading
          width: 14
          height: 14
          anchors.verticalCenter: parent.verticalCenter
          color: SwampTheme.Palette.accent
        }

        UI.CrispText {
          anchors.verticalCenter: parent.verticalCenter
          text: {
            if (!root.svc) return ""
            if (root.svc.offlineDownloading) {
              const done = Number(root.svc.offline.completedCount) || 0
              const pend = Number(root.svc.offline.pendingCount) || 0
              const total = Math.max(Number(root.svc.offline.totalQueued) || 0, done + pend)
              return SwampTheme.Strings.t("offline.saving").arg(done).arg(total)
            }
            if (root.svc.offline.lastError) return String(root.svc.offline.lastError)
            return SwampTheme.Strings.t("offline.summary")
              .arg(root.svc.offlineTrackCount)
              .arg(Model.formatBytes(root.svc.offlineTotalBytes))
          }
          role: "caption"
          color: (root.svc && !!root.svc.offline.lastError && !root.svc.offlineDownloading)
            ? SwampTheme.Palette.danger
            : SwampTheme.Palette.secondary
        }
      }
    }

    RowList {
      id: rowList
      svc: root.svc
      width: parent.width
      height: Math.max(120, parent.height - 38 - (offlineBar.visible ? 48 : 0))
      rows: root.computedRows
      loading: !root.showSignedOutPrompt && root.loading
      emptyText: root.showSignedOutPrompt
        ? SwampTheme.Strings.t("library.signInPrompt")
        : (root.section === "offline"
          ? SwampTheme.Strings.t("offline.empty")
          : SwampTheme.Strings.t("library.empty").arg(SwampTheme.Strings.t("library.tab." + root.section)))
      emptyActionLabel: root.showSignedOutPrompt ? SwampTheme.Strings.t("library.signInButton") : ""
      onEmptyActionClicked: if (root.svc) root.svc.beginSignIn()
      onActivateItem: function(r) {
        if (root.section === "offline" && root.svc && r && r.item) {
          if (r.item.offlineCollectionId) {
            root.svc.playOffline(r.item.offlineCollectionId, "", false)
            return
          }
          if (r.item.videoId) {
            root.svc.playOffline("", r.item.videoId, false)
            return
          }
        }
        root.activateItem(r)
      }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
    }
  }
}
