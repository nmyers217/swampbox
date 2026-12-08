import QtQuick
import qs.Commons
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Combined Home & Instant Search view with search suggestions and filter chips.
Item {
  id: root

  property var svc: null
  property bool active: false

  signal activateItem(var row)
  signal openMore(string browseId, string params)
  signal playNextItem(var item)
  signal addToQueueItem(var item)
  signal saveToPlaylistItem(var item)
  signal radioItem(var item)

  property string query: ""
  property string filter: ""
  property var suggestions: []
  property var homeRows: []
  property var searchRows: []
  property bool loading: false
  property bool homeLoaded: false

  function focusSearch() {
    searchInput.forceActiveFocus()
    searchInput.selectAll()
  }

  function moveCursor(delta) { rowList.moveCursor(delta) }
  function activateCurrent() { rowList.activateCurrent() }

  function loadHome() {
    if (!svc || !svc.engineReady) return
    loading = true
    svc.fetchHome(function(ok, data) {
      root.loading = false
      if (ok && data && Array.isArray(data.sections)) {
        root.homeRows = Model.shelfRows(data.sections, 8)
        root.homeLoaded = true
      }
    })
  }

  function runSearch(q, f) {
    const trimmed = String(q || "").trim()
    query = trimmed
    suggestions = []
    if (!trimmed) {
      searchRows = []
      if (!homeLoaded) loadHome()
      return
    }
    if (!svc || !svc.engineReady) return
    loading = true
    svc.fetchSearch(trimmed, f || "", function(ok, data) {
      root.loading = false
      if (ok && data) {
        root.searchRows = Model.searchRows(data, f || "")
      }
    })
  }

  onActiveChanged: {
    if (active && !homeLoaded && !query) loadHome()
  }

  Connections {
    target: root.svc
    function onAccountKeyChanged() {
      root.homeRows = []
      root.homeLoaded = false
      if (root.active && root.svc && root.svc.engineReady && !root.query) {
        root.loadHome()
      }
    }
    function onEngineReadyChanged() {
      if (root.active && root.svc && root.svc.engineReady && !root.homeLoaded && !root.query) {
        root.loadHome()
      }
    }
  }

  Timer {
    id: suggestTimer
    interval: 220
    onTriggered: {
      const q = searchInput.text.trim()
      if (!q || !root.svc || !root.svc.engineReady) {
        root.suggestions = []
        return
      }
      root.svc.fetchSuggestions(q, function(ok, data) {
        if (ok && data && Array.isArray(data.suggestions) && searchInput.activeFocus) {
          root.suggestions = data.suggestions.slice(0, 6)
        }
      })
    }
  }

  Column {
    anchors.fill: parent
    spacing: 8

    // Search input bar
    Rectangle {
      width: parent.width
      height: 36
      radius: 10
      color: SwampTheme.Palette.fill
      border.width: 1
      border.color: searchInput.activeFocus ? SwampTheme.Palette.accent : SwampTheme.Palette.hairline

      Row {
        anchors.fill: parent
        anchors.leftMargin: 10
        anchors.rightMargin: 6
        spacing: 8

        UI.Glyph {
          anchors.verticalCenter: parent.verticalCenter
          name: "search"
          size: 15
          color: SwampTheme.Palette.secondary
        }

        TextInput {
          id: searchInput
          anchors.verticalCenter: parent.verticalCenter
          width: Math.max(80, parent.width - 56)
          color: SwampTheme.Palette.text
          font.family: Style.fontFamily
          font.pixelSize: Math.max(12, Style.font.body)
          renderType: Text.NativeRendering
          font.hintingPreference: Font.PreferVerticalHinting
          selectByMouse: true
          clip: true
          onTextEdited: suggestTimer.restart()
          onAccepted: root.runSearch(text, root.filter)
          Keys.onEscapePressed: {
            if (root.suggestions.length) {
              root.suggestions = []
            } else if (text !== "") {
              text = ""
              root.filter = ""
              root.runSearch("", "")
            } else {
              focus = false
            }
          }

          UI.CrispText {
            anchors.fill: parent
            verticalAlignment: Text.AlignVCenter
            visible: searchInput.text === ""
            text: "Search songs, albums, artists, playlists…  (/)"
            role: "caption"
          }
        }

        UI.HitButton {
          visible: searchInput.text !== ""
          anchors.verticalCenter: parent.verticalCenter
          glyph: "close"
          glyphSize: 13
          circular: true
          onClicked: {
            searchInput.text = ""
            root.filter = ""
            root.runSearch("", "")
          }
        }
      }
    }

    // Live search suggestions strip
    Flow {
      visible: root.suggestions.length > 0
      width: parent.width
      spacing: 6

      Repeater {
        model: root.suggestions
        delegate: UI.HitButton {
          required property string modelData
          label: modelData
          onClicked: {
            searchInput.text = modelData
            root.runSearch(modelData, root.filter)
          }
        }
      }
    }

    // Filter chips when showing search results
    Row {
      visible: root.query !== ""
      width: parent.width
      spacing: 6

      Repeater {
        model: [
          { key: "", label: "All" },
          { key: "songs", label: "Songs" },
          { key: "albums", label: "Albums" },
          { key: "artists", label: "Artists" },
          { key: "playlists", label: "Playlists" },
          { key: "videos", label: "Videos" }
        ]
        delegate: UI.HitButton {
          required property var modelData
          label: modelData.label
          active: root.filter === modelData.key
          solid: root.filter === modelData.key
          onClicked: {
            root.filter = modelData.key
            root.runSearch(root.query, modelData.key)
          }
        }
      }
    }

    // Results or Home shelves
    RowList {
      id: rowList
      width: parent.width
      height: Math.max(120, parent.height - y)
      rows: root.query !== "" ? root.searchRows : root.homeRows
      loading: root.loading
      emptyText: root.query !== "" ? "No results for \"" + root.query + "\"" : "Loading Home…"
      onActivateItem: function(r) { root.activateItem(r) }
      onOpenMore: function(id, params) { root.openMore(id, params) }
      onPlayNextItem: function(it) { root.playNextItem(it) }
      onAddToQueueItem: function(it) { root.addToQueueItem(it) }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
      onRadioItem: function(it) { root.radioItem(it) }
    }
  }
}
