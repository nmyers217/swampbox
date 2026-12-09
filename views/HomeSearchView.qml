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
  signal returnFocusRequested()

  property string query: ""
  property string filter: ""
  property var suggestions: []
  property int suggestCursor: -1
  property var homeRows: []
  property var searchRows: []
  property bool loading: false
  property bool homeLoaded: false

  readonly property var filterKeys: ["", "songs", "albums", "artists", "playlists", "videos"]

  function focusSearch() {
    suggestCursor = -1
    searchInput.forceActiveFocus()
    searchInput.selectAll()
  }

  function moveCursor(delta) { rowList.moveCursor(delta) }
  function moveHorizontal(delta) { return rowList.moveHorizontal(delta) }
  function jumpEdge(toEnd) { rowList.jumpEdge(toEnd) }
  function activateCurrent() { rowList.activateCurrent() }
  function currentItem() { return rowList.currentItem() }
  function currentRow() { return rowList.currentRow() }

  function cycleSubSection(delta) {
    if (query === "") return false
    const idx = filterKeys.indexOf(filter)
    const next = ((idx < 0 ? 0 : idx) + (delta > 0 ? 1 : -1) + filterKeys.length) % filterKeys.length
    filter = filterKeys[next]
    runSearch(query, filter)
    return true
  }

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
          readonly property bool isHintTarget: true
          function hintActivate() { root.focusSearch() }
          activeFocusOnTab: true
          anchors.verticalCenter: parent.verticalCenter
          width: Math.max(80, parent.width - 56)
          color: SwampTheme.Palette.text
          font.family: Style.fontFamily
          font.pixelSize: Math.max(12, Style.font.body)
          renderType: Text.NativeRendering
          font.hintingPreference: Font.PreferVerticalHinting
          selectByMouse: true
          clip: true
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
          Keys.onDownPressed: function(event) {
            if (root.suggestions.length > 0) {
              root.suggestCursor = (root.suggestCursor + 1) % root.suggestions.length
            } else {
              root.returnFocusRequested()
              rowList.moveCursor(1)
            }
            event.accepted = true
          }
          Keys.onUpPressed: function(event) {
            if (root.suggestions.length > 0) {
              root.suggestCursor = (root.suggestCursor - 1 + root.suggestions.length) % root.suggestions.length
              event.accepted = true
            }
          }
          Keys.onEscapePressed: function(event) {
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

          UI.CrispText {
            anchors.fill: parent
            verticalAlignment: Text.AlignVCenter
            visible: searchInput.text === ""
            text: SwampTheme.Strings.t("search.placeholder")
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
      onPlayNextItem: function(it) { root.playNextItem(it) }
      onAddToQueueItem: function(it) { root.addToQueueItem(it) }
      onSaveToPlaylistItem: function(it) { root.saveToPlaylistItem(it) }
      onRadioItem: function(it) { root.radioItem(it) }
    }
  }
}
