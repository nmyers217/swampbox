import QtQuick
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Full Apple-style Queue view: Now Playing, Up Next, Autoplay, reorder, remove, jump, and continuation paging.
Item {
  id: root

  property var svc: null
  property bool active: false

  signal saveToPlaylistItem(var item)

  property bool loadingMore: false

  function moveCursor(delta) { rowList.moveCursor(delta) }
  function moveHorizontal(delta) { return rowList.moveHorizontal(delta) }
  function jumpEdge(toEnd) { rowList.jumpEdge(toEnd) }
  function activateCurrent() { rowList.activateCurrent() }
  function currentItem() { return rowList.currentItem() }
  function currentRow() { return rowList.currentRow() }
  function moveSelectedInQueue(delta) {
    const r = rowList.currentRow()
    if (!svc || !r || r.automix || r.current || typeof r.queueIndex !== "number") return false
    const fromIdx = r.queueIndex
    const toIdx = fromIdx + (delta > 0 ? 1 : -1)
    if (toIdx < 0) return false
    svc.queueMove(fromIdx, toIdx)
    rowList.moveCursor(delta)
    return true
  }
  function removeSelectedFromQueue() {
    const r = rowList.currentRow()
    if (!svc || !r || r.current || typeof r.queueIndex !== "number") return false
    svc.queueRemove(r.queueIndex, !!r.automix)
    return true
  }

  readonly property var queueRows: svc ? Model.upNextRows(svc.queue) : []

  onActiveChanged: {
    if (active && svc && svc.engineReady) svc.refreshQueue()
  }

  Connections {
    target: root.svc
    function onEngineReadyChanged() {
      if (root.active && root.svc && root.svc.engineReady) root.svc.refreshQueue()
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

        UI.HitButton {
          glyph: "shuffle"
          label: SwampTheme.Strings.t("transport.shuffle")
          glyphSize: 13
          active: !!root.svc && root.svc.shuffled
          solid: !!root.svc && root.svc.shuffled
          onClicked: if (root.svc) root.svc.toggleShuffle()
        }

        UI.HitButton {
          glyph: (root.svc && root.svc.repeatMode === "ONE") ? "repeat-one" : "repeat"
          label: root.svc ? Model.repeatLabel(root.svc.repeatMode) : SwampTheme.Strings.t("transport.repeat")
          glyphSize: 13
          active: !!root.svc && root.svc.repeatMode !== "NONE"
          solid: !!root.svc && root.svc.repeatMode !== "NONE"
          onClicked: if (root.svc) root.svc.cycleRepeat()
        }
      }

      UI.HitButton {
        visible: !!root.svc && root.svc.queue && root.svc.queue.more === true
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        label: root.loadingMore
          ? SwampTheme.Strings.t("queue.loading")
          : SwampTheme.Strings.t("queue.loadMore")
        enabled: !root.loadingMore
        onClicked: {
          if (!root.svc) return
          root.loadingMore = true
          root.svc.queueMore(function() {
            root.loadingMore = false
            root.svc.refreshQueue()
          })
        }
      }
    }

    RowList {
      id: rowList
      svc: root.svc
      width: parent.width
      height: Math.max(120, parent.height - 38)
      rows: root.queueRows
      queueMode: true
      emptyText: SwampTheme.Strings.t("queue.empty")
      onActivateItem: function(row) {
        if (!root.svc || !row) return
        if (typeof row.queueIndex === "number") {
          root.svc.queueJump(row.queueIndex, !!row.automix)
        }
      }
      onMoveQueueItem: function(fromIdx, toIdx) {
        if (root.svc) root.svc.queueMove(fromIdx, toIdx)
      }
      onRemoveQueueItem: function(idx, automix) {
        if (root.svc) root.svc.queueRemove(idx, automix)
      }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
    }
  }
}
