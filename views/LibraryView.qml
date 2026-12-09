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

  readonly property var sectionKeys: ["playlists", "songs", "albums", "artists"]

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
    if (section === "songs") return false
    gridMode = !gridMode
    return true
  }
  function refreshCurrent() { loadSection(section, true) }

  readonly property var computedRows: {
    if (!currentData) return []
    if (section === "songs") return Model.trackRows(currentData.tracks || [])
    const secs = currentData.sections || []
    return gridMode ? Model.gridRows(secs) : Model.sectionRows(secs)
  }

  function loadSection(sec, force) {
    section = sec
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

  // Signed-out prompt
  Column {
    visible: !root.svc || !root.svc.signedIn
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

  Column {
    visible: !!root.svc && root.svc.signedIn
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
            { key: "artists", label: SwampTheme.Strings.t("library.tab.artists") }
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
          visible: root.section !== "songs"
          glyph: root.gridMode ? "list" : "grid"
          glyphSize: 14
          circular: true
          tooltip: root.gridMode
            ? SwampTheme.Strings.t("library.listView")
            : SwampTheme.Strings.t("library.gridView")
          onClicked: root.gridMode = !root.gridMode
        }

        UI.HitButton {
          glyph: "forward"
          glyphSize: 14
          circular: true
          tooltip: SwampTheme.Strings.t("library.refresh")
          onClicked: root.loadSection(root.section, true)
        }
      }
    }

    RowList {
      id: rowList
      width: parent.width
      height: Math.max(120, parent.height - 38)
      rows: root.computedRows
      loading: root.loading
      emptyText: SwampTheme.Strings.t("library.empty").arg(SwampTheme.Strings.t("library.tab." + root.section))
      onActivateItem: function(r) { root.activateItem(r) }
      onPlayNextItem: function(it) { root.playNextItem(it) }
      onAddToQueueItem: function(it) { root.addToQueueItem(it) }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
      onRadioItem: function(it) { root.radioItem(it) }
    }
  }
}
