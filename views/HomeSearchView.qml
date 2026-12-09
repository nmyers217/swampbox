import QtQuick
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
  signal saveToPlaylistItem(var item)
  signal returnFocusRequested()

  property string query: ""
  property string filter: ""
  property var suggestions: []
  property int suggestCursor: -1
  property var homeRows: []
  property var searchRows: []
  property bool loading: false
  property bool homeLoaded: false

  readonly property alias navTarget: rowList

  function focusSearch() {
    suggestCursor = -1
    searchInput.focusInput()
  }

  function loadHome() {
    if (!svc || !svc.engineReady) return
    loading = true
    svc.rpc("home", {}, function(ok, data) {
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
    const searchArgs = { q: trimmed }
    if (f) searchArgs.filter = f
    svc.rpc("search", searchArgs, function(ok, data) {
      root.loading = false
      if (ok && data) {
        root.searchRows = Model.searchRows(data, f || "")
      }
    })
  }

  onActiveChanged: {
    if (active && !homeLoaded && !query) loadHome()
  }
  Component.onCompleted: {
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
      root.svc.rpc("suggest", { q: q }, function(ok, data) {
        if (ok && data && Array.isArray(data.suggestions) && searchInput.inputActiveFocus) {
          root.suggestions = data.suggestions.slice(0, 6)
        }
      })
    }
  }

  Column {
    anchors.fill: parent
    spacing: 8

    // Search input bar
    UI.TextField {
      id: searchInput
      width: parent.width
      leadingGlyph: "search"
      placeholder: SwampTheme.Strings.t("search.placeholder")
      clearable: true
      hintable: true
      onTextEdited: {
        root.suggestCursor = -1
        suggestTimer.restart()
      }
      onAccepted: {
        if (root.suggestCursor >= 0 && root.suggestCursor < root.suggestions.length) {
          const pick = root.suggestions[root.suggestCursor]
          text = pick
          root.suggestCursor = -1
          root.runSearch(pick, root.filter)
        } else {
          root.runSearch(text, root.filter)
        }
        root.returnFocusRequested()
      }
      onCleared: {
        root.filter = ""
        root.runSearch("", "")
      }
      onKeyPressed: function(event) {
        if (event.key === Qt.Key_Down) {
          if (root.suggestions.length > 0) {
            root.suggestCursor = (root.suggestCursor + 1) % root.suggestions.length
          } else {
            root.returnFocusRequested()
            rowList.moveCursor(1)
          }
          event.accepted = true
        } else if (event.key === Qt.Key_Up) {
          if (root.suggestions.length > 0) {
            root.suggestCursor = (root.suggestCursor - 1 + root.suggestions.length) % root.suggestions.length
            event.accepted = true
          }
        } else if (event.key === Qt.Key_Escape) {
          if (root.suggestions.length) {
            root.suggestions = []
            root.suggestCursor = -1
          } else if (text !== "") {
            text = ""
            root.filter = ""
            root.runSearch("", "")
          } else {
            root.returnFocusRequested()
          }
          event.accepted = true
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
          required property int index
          required property string modelData
          label: modelData
          active: root.suggestCursor === index
          solid: root.suggestCursor === index
          onClicked: {
            searchInput.text = modelData
            root.suggestCursor = -1
            root.runSearch(modelData, root.filter)
            root.returnFocusRequested()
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
          { key: "", label: SwampTheme.Strings.t("search.filter.all") },
          { key: "songs", label: SwampTheme.Strings.t("search.filter.songs") },
          { key: "albums", label: SwampTheme.Strings.t("search.filter.albums") },
          { key: "artists", label: SwampTheme.Strings.t("search.filter.artists") },
          { key: "playlists", label: SwampTheme.Strings.t("search.filter.playlists") },
          { key: "videos", label: SwampTheme.Strings.t("search.filter.videos") }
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
      svc: root.svc
      width: parent.width
      height: Math.max(120, parent.height - y)
      rows: root.query !== "" ? root.searchRows : root.homeRows
      loading: root.loading
      emptyText: root.query !== ""
        ? SwampTheme.Strings.t("search.noResults").arg(root.query)
        : SwampTheme.Strings.t("search.loadingHome")
      onActivateItem: function(r) { root.activateItem(r) }
      onOpenMore: function(id, params) { root.openMore(id, params) }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
    }
  }
}
