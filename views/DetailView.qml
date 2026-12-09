import QtQuick
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Album, Playlist (with real LM/PL playlist queuing!), and Artist detail view.
Item {
  id: root

  property var svc: null
  property string browseId: ""
  property var detail: null
  property bool loading: false
  property bool loadingMore: false

  signal backRequested()
  signal activateItem(var row)
  signal openMore(string browseId, string params)
  signal playNextItem(var item)
  signal addToQueueItem(var item)
  signal saveToPlaylistItem(var item)
  signal radioItem(var item)

  function moveCursor(delta) { rowList.moveCursor(delta) }
  function moveHorizontal(delta) { return rowList.moveHorizontal(delta) }
  function jumpEdge(toEnd) { rowList.jumpEdge(toEnd) }
  function activateCurrent() { rowList.activateCurrent() }
  function currentItem() { return rowList.currentItem() }
  function currentRow() { return rowList.currentRow() }

  function open(id) {
    if (!id || !svc) return
    browseId = id
    detail = null
    loading = true
    svc.fetchBrowse(id, "", function(ok, data) {
      root.loading = false
      if (ok && data && root.browseId === id) {
        root.detail = data
      }
    })
  }

  function loadMoreTracks() {
    if (!svc || !detail || !detail.continuation || loadingMore) return
    loadingMore = true
    const id = browseId
    svc.fetchBrowse(id, detail.continuation, function(ok, data) {
      root.loadingMore = false
      if (ok && data && root.browseId === id && root.detail) {
        const merged = Object.assign({}, root.detail)
        merged.tracks = (root.detail.tracks || []).concat(data.tracks || [])
        merged.continuation = data.continuation || ""
        root.detail = merged
      }
    })
  }

  readonly property var rows: {
    if (!detail) return []
    if (detail.kind === "album" || detail.kind === "playlist") {
      return Model.trackRows(detail.tracks || [])
    }
    return Model.shelfRows(detail.sections || [], 8)
  }

  readonly property string realPlaylistId: (detail && detail.playlistId) ? String(detail.playlistId) : ""
  readonly property bool canPinOffline: !!detail && (detail.kind === "album" || detail.kind === "playlist") && browseId !== ""
  readonly property bool isPinnedOffline: canPinOffline && !!svc && svc.isCollectionPinned(browseId)
  readonly property var pinnedInfo: isPinnedOffline && svc ? svc.offlineCollection(browseId) : null

  Column {
    anchors.fill: parent
    spacing: 10

    // Top back bar
    Row {
      width: parent.width
      spacing: 8

      UI.HitButton {
        glyph: "back"
        label: SwampTheme.Strings.t("nav.back")
        glyphSize: 14
        onClicked: root.backRequested()
      }

      UI.CrispText {
        anchors.verticalCenter: parent.verticalCenter
        width: Math.max(80, parent.width - 90)
        text: root.detail ? (root.detail.title || "") : SwampTheme.Strings.t("detail.loading")
        role: "title"
      }
    }

    // Hero card
    Rectangle {
      visible: root.detail !== null
      width: parent.width
      height: 118
      radius: 12
      color: SwampTheme.Palette.fill
      border.width: 1
      border.color: SwampTheme.Palette.hairline

      Row {
        anchors.fill: parent
        anchors.margins: 10
        spacing: 14

        UI.RoundedArt {
          width: 96
          height: 96
          radius: 10
          circle: !!root.detail && root.detail.kind === "artist"
          source: root.detail ? (root.detail.thumb || "") : ""
          glyph: (root.detail && root.detail.kind === "artist") ? "artist" : "note"
        }

        Column {
          width: Math.max(100, parent.width - 110)
          anchors.verticalCenter: parent.verticalCenter
          spacing: 5

          UI.CrispText {
            width: parent.width
            text: root.detail ? (root.detail.title || "") : ""
            role: "hero"
          }

          UI.CrispText {
            width: parent.width
            visible: text !== ""
            text: root.detail
              ? (root.detail.author || Model.artistsText(root.detail.artists) || root.detail.subtitle || "")
              : ""
            role: "meta"
          }

          UI.CrispText {
            width: parent.width
            visible: text !== "" && text !== (root.detail ? root.detail.author : "")
            text: root.detail ? (root.detail.subtitle || "") : ""
            role: "caption"
          }

          Row {
            spacing: 8

            UI.HitButton {
              visible: root.realPlaylistId !== "" || (!!root.detail && root.detail.tracks && root.detail.tracks.length > 0)
              glyph: "play"
              label: SwampTheme.Strings.t("transport.play")
              glyphSize: 13
              solid: true
              onClicked: {
                if (!root.svc || !root.detail) return
                if (root.realPlaylistId !== "") {
                  const first = (root.detail.tracks && root.detail.tracks.length > 0) ? root.detail.tracks[0] : null
                  if (first && first.videoId) {
                    root.svc.playItem({ videoId: first.videoId, playlistId: root.realPlaylistId })
                  } else {
                    root.svc.playItem({ playlistId: root.realPlaylistId })
                  }
                } else if (root.detail.tracks && root.detail.tracks[0]) {
                  root.svc.playItem({ videoId: root.detail.tracks[0].videoId })
                }
              }
            }

            UI.HitButton {
              visible: root.realPlaylistId !== "" || (!!root.detail && !!root.detail.shuffle)
              glyph: "shuffle"
              label: SwampTheme.Strings.t("transport.shuffle")
              glyphSize: 13
              onClicked: {
                if (!root.svc || !root.detail) return
                if (root.detail.shuffle && root.detail.shuffle.playlistId) {
                  root.svc.playItem({
                    videoId: root.detail.shuffle.videoId || "",
                    playlistId: root.detail.shuffle.playlistId,
                    params: root.detail.shuffle.params || ""
                  })
                } else if (root.realPlaylistId !== "") {
                  root.svc.playItem({ playlistId: root.realPlaylistId, shuffle: true })
                }
              }
            }

            UI.HitButton {
              visible: !!root.detail && !!root.detail.radio
              glyph: "radio"
              label: SwampTheme.Strings.t("detail.radio")
              glyphSize: 13
              onClicked: {
                if (!root.svc || !root.detail || !root.detail.radio) return
                root.svc.startRadio(root.detail.radio)
              }
            }

            UI.HitButton {
              visible: root.canPinOffline
              glyph: root.isPinnedOffline ? "check" : "download"
              active: root.isPinnedOffline
              label: {
                if (!root.isPinnedOffline) return SwampTheme.Strings.t("offline.save")
                if (root.pinnedInfo && root.pinnedInfo.cachedCount < root.pinnedInfo.totalCount) {
                  return SwampTheme.Strings.t("offline.saving")
                    .arg(root.pinnedInfo.cachedCount)
                    .arg(root.pinnedInfo.totalCount)
                }
                return SwampTheme.Strings.t("offline.saved")
              }
              glyphSize: 13
              onClicked: {
                if (!root.svc || !root.detail) return
                if (root.isPinnedOffline) {
                  root.svc.unpinCollection(root.browseId)
                } else {
                  root.svc.pinCollection({
                    collectionId: root.browseId,
                    kind: root.detail.kind || "playlist",
                    title: root.detail.title || "",
                    subtitle: root.detail.author || Model.artistsText(root.detail.artists) || root.detail.subtitle || "",
                    thumb: root.detail.thumb || "",
                    playlistId: root.realPlaylistId,
                    tracks: (!root.detail.continuation && Array.isArray(root.detail.tracks)) ? root.detail.tracks : []
                  })
                }
              }
            }
          }
        }
      }
    }

    // Tracks or Artist sections
    RowList {
      id: rowList
      svc: root.svc
      width: parent.width
      height: Math.max(120, parent.height - (root.detail ? 166 : 42) - (moreTracksBtn.visible ? 36 : 0))
      rows: root.rows
      loading: root.loading
      emptyText: SwampTheme.Strings.t("detail.noTracks")
      onActivateItem: function(row) {
        if (!row || !row.item) return
        // Ensure playlist tracks play inside this real playlist (never Radio mode!)
        if (row.item.videoId && root.realPlaylistId !== "" && root.svc) {
          root.svc.playItem({ videoId: row.item.videoId, playlistId: root.realPlaylistId })
        } else {
          root.activateItem(row)
        }
      }
      onOpenMore: function(id, params) { root.openMore(id, params) }
      onPlayNextItem: function(it) { root.playNextItem(it) }
      onAddToQueueItem: function(it) { root.addToQueueItem(it) }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
      onRadioItem: function(it) { root.radioItem(it) }
    }

    UI.HitButton {
      id: moreTracksBtn
      visible: !!root.detail && !!root.detail.continuation
      anchors.horizontalCenter: parent.horizontalCenter
      label: root.loadingMore
        ? SwampTheme.Strings.t("detail.loadingMore")
        : SwampTheme.Strings.t("detail.loadMore")
      enabled: !root.loadingMore
      onClicked: root.loadMoreTracks()
    }
  }
}
