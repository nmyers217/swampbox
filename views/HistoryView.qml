import QtQuick
import "../lib/Model.js" as Model
import "../ui" as UI

// Dated YouTube Music listening history view.
Item {
  id: root

  property var svc: null
  property bool active: false

  signal activateItem(var row)
  signal playNextItem(var item)
  signal addToQueueItem(var item)
  signal saveToPlaylistItem(var item)
  signal radioItem(var item)

  property var rows: []
  property bool loading: false
  property bool loaded: false

  function moveCursor(delta) { rowList.moveCursor(delta) }
  function moveHorizontal(delta) { return rowList.moveHorizontal(delta) }
  function jumpEdge(toEnd) { rowList.jumpEdge(toEnd) }
  function activateCurrent() { rowList.activateCurrent() }
  function currentItem() { return rowList.currentItem() }
  function currentRow() { return rowList.currentRow() }
  function refreshCurrent() { loadHistory() }

  function loadHistory() {
    if (!svc || !svc.engineReady || !svc.signedIn) return
    loading = true
    svc.fetchLibrary("history", function(ok, data) {
      root.loading = false
      if (ok && data && Array.isArray(data.sections)) {
        root.rows = Model.sectionRows(data.sections)
        root.loaded = true
      }
    })
  }

  onActiveChanged: if (active && !loaded) loadHistory()

  Connections {
    target: root.svc
    function onAccountKeyChanged() {
      root.rows = []
      root.loaded = false
      if (root.active && root.svc && root.svc.engineReady && root.svc.signedIn) {
        root.loadHistory()
      }
    }
    function onEngineReadyChanged() {
      if (root.active && !root.loaded && root.svc && root.svc.engineReady && root.svc.signedIn) {
        root.loadHistory()
      }
    }
  }

  Column {
    visible: !root.svc || !root.svc.signedIn
    anchors.centerIn: parent
    spacing: 10

    UI.CrispText {
      anchors.horizontalCenter: parent.horizontalCenter
      text: "Sign in to view your listening history"
      role: "title"
    }
    UI.HitButton {
      anchors.horizontalCenter: parent.horizontalCenter
      label: "Sign in to YouTube Music"
      solid: true
      onClicked: if (root.svc) root.svc.beginSignIn()
    }
  }

  Column {
    visible: !!root.svc && root.svc.signedIn
    anchors.fill: parent
    spacing: 6

    Item {
      width: parent.width
      height: 28

      UI.CrispText {
        anchors.left: parent.left
        anchors.verticalCenter: parent.verticalCenter
        text: "Listening History"
        role: "heading"
      }

      UI.HitButton {
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        glyph: "forward"
        glyphSize: 13
        circular: true
        tooltip: "Refresh history"
        onClicked: root.loadHistory()
      }
    }

    RowList {
      id: rowList
      width: parent.width
      height: Math.max(120, parent.height - 34)
      rows: root.rows
      loading: root.loading
      emptyText: "No listening history yet"
      onActivateItem: function(r) { root.activateItem(r) }
      onPlayNextItem: function(it) { root.playNextItem(it) }
      onAddToQueueItem: function(it) { root.addToQueueItem(it) }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
      onRadioItem: function(it) { root.radioItem(it) }
    }
  }
}
