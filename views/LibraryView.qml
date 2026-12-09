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
  signal playNextItem(var item)
  signal addToQueueItem(var item)
  signal saveToPlaylistItem(var item)
  signal radioItem(var item)

  property string section: "playlists"
  property bool gridMode: true
  property bool loading: false
  property var cache: ({})
  property var currentData: null

  readonly property var sectionKeys: ["playlists", "songs", "albums", "artists", "offline"]
  readonly property bool likedPinned: !!svc && svc.isCollectionPinned("liked")
  readonly property var likedPinInfo: likedPinned && svc ? svc.offlineCollection("liked") : null
  readonly property bool showSignedOutPrompt: section !== "offline" && (!svc || !svc.signedIn)

  function moveCursor(delta) { rowList.moveCursor(delta) }
  function moveHorizontal(delta) { return rowList.moveHorizontal(delta) }
  function jumpEdge(toEnd) { rowList.jumpEdge(toEnd) }
  function activateCurrent() { rowList.activateCurrent() }
  function currentItem() { return rowList.currentItem() }
  function currentRow() { return rowList.currentRow() }
  function cycleSubSection(delta) {
    const idx = sectionKeys.indexOf(section)
    const next = ((idx < 0 ? 0 : idx) + (delta > 0 ? 1 : -1) + sectionKeys.length) % sectionKeys.length
    loadSection(sectionKeys[next], false)
    return true
  }
  function toggleViewMode() {
    if (section === "songs" || section === "offline") return false
    gridMode = !gridMode
    return true
  }
  function refreshCurrent() {
    if (section === "offline") {
      if (svc) svc.refreshOffline()
      return
    }
    loadSection(section, true)
  }

  readonly property var computedRows: {
    if (section === "offline") {
      if (!svc || !svc.offline) return []
      const out = []
      const cols = Array.isArray(svc.offline.collections) ? svc.offline.collections : []
      if (cols.length > 0) {
        out.push({ header: SwampTheme.Strings.t("offline.collectionsHeader") })
        for (let i = 0; i < cols.length; i++) {
          const c = cols[i]
          out.push({
            item: {
              kind: c.kind || "playlist",
              offlineCollectionId: c.id,
              title: c.title || c.id,
              subtitle: SwampTheme.Strings.t("offline.collectionProgress")
                .arg(Number(c.cachedCount) || 0)
                .arg(Number(c.totalCount) || 0)
                .arg(Model.formatBytes(c.sizeBytes || 0)),
              thumb: c.thumb || ""
            }
          })
        }
      }
      const tracks = Array.isArray(svc.offline.tracks) ? svc.offline.tracks : []
      if (tracks.length > 0) {
        out.push({ header: SwampTheme.Strings.t("offline.tracksHeader") })
        for (let j = 0; j < tracks.length; j++) {
          const t = tracks[j]
          out.push({ item: t, n: j + 1, offlineTrack: true })
        }
      }
      return out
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
      visible: root.section === "offline" && !!root.svc && (root.svc.offlineTrackCount > 0 || root.svc.offlineDownloading || root.svc.offlineLastError !== "")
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

        UI.LoadingRing {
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
              return SwampTheme.Strings.t("offline.saving")
                .arg(root.svc.offlineCompletedCount)
                .arg(Math.max(root.svc.offlineTotalQueued, root.svc.offlineCompletedCount + root.svc.offlinePendingCount))
            }
            if (root.svc.offlineLastError !== "") return root.svc.offlineLastError
            return SwampTheme.Strings.t("offline.summary")
              .arg(root.svc.offlineTrackCount)
              .arg(Model.formatBytes(root.svc.offlineTotalBytes))
          }
          role: "caption"
          color: (root.svc && root.svc.offlineLastError !== "" && !root.svc.offlineDownloading)
            ? SwampTheme.Palette.danger
            : SwampTheme.Palette.secondary
        }
      }
    }

    // Signed-out prompt (hidden when browsing Offline tab)
    Item {
      visible: root.showSignedOutPrompt
      width: parent.width
      height: Math.max(120, parent.height - 38)

      Column {
        anchors.centerIn: parent
        spacing: 10

        UI.CrispText {
          anchors.horizontalCenter: parent.horizontalCenter
          text: SwampTheme.Strings.t("library.signInPrompt")
          role: "title"
        }

        UI.HitButton {
          anchors.horizontalCenter: parent.horizontalCenter
          label: SwampTheme.Strings.t("library.signInButton")
          solid: true
          onClicked: if (root.svc) root.svc.beginSignIn()
        }
      }
    }

    RowList {
      id: rowList
      visible: !root.showSignedOutPrompt
      svc: root.svc
      width: parent.width
      height: Math.max(120, parent.height - 38 - (offlineBar.visible ? 48 : 0))
      rows: root.computedRows
      loading: root.loading
      emptyText: root.section === "offline"
        ? SwampTheme.Strings.t("offline.empty")
        : SwampTheme.Strings.t("library.empty").arg(SwampTheme.Strings.t("library.tab." + root.section))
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
      onPlayNextItem: function(it) { root.playNextItem(it) }
      onAddToQueueItem: function(it) { root.addToQueueItem(it) }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
      onRadioItem: function(it) { root.radioItem(it) }
    }
  }
}
