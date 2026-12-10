import QtQuick
import qs.Commons
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Unified virtualized list rendering headers, horizontal artwork shelves,
// wrapping artwork grids, and keyboard-navigable track/item rows.
Item {
  id: root

  // Array of Model.js row objects:
  //   { header, more?, moreParams?, upNext? }
  //   { shelf: true, items: [...] }
  //   { grid: true, items: [...] }
  //   { item, label?, n?, queueIndex?, current?, automix? }
  property var rows: []
  property var svc: null
  property int cursor: -1
  property int colCursor: 0
  property bool queueMode: false
  property bool loading: false
  property string emptyText: "Nothing here yet"
  property string emptyActionLabel: ""

  signal activateItem(var row)
  signal openMore(string browseId, string params)
  signal saveToPlaylistItem(var item)
  signal moveQueueItem(int fromIdx, int toIdx)
  signal removeQueueItem(int idx, bool automix)
  signal emptyActionClicked()

  activeFocusOnTab: visible && rows.length > 0

  readonly property int gridCols: Math.max(3, Math.floor((listView.width + 10) / 138))

  function currentRow() {
    return (cursor >= 0 && cursor < rows.length) ? rows[cursor] : null
  }

  function moveCursor(delta) {
    const r = currentRow()
    // Inside a wrapping grid, Up/Down steps by gridCols before leaving the grid row.
    if (r && r.grid && Array.isArray(r.items) && r.items.length > 0) {
      const targetCol = colCursor + (delta > 0 ? gridCols : -gridCols)
      if (targetCol >= 0 && targetCol < r.items.length) {
        colCursor = targetCol
        listView.positionViewAtIndex(cursor, ListView.Contain)
        return
      }
    }
    const steps = Math.max(1, Math.abs(delta))
    const dir = delta > 0 ? 1 : -1
    let next = cursor
    for (let s = 0; s < steps; s++) {
      next = Model.moveCursor(rows, next, dir)
    }
    if (next >= 0) {
      cursor = next
      const nr = rows[cursor]
      if (nr && (nr.shelf || nr.grid) && Array.isArray(nr.items) && nr.items.length > 0) {
        colCursor = Math.max(0, Math.min(nr.items.length - 1, colCursor))
      } else {
        colCursor = 0
      }
      listView.positionViewAtIndex(cursor, ListView.Contain)
    }
  }

  function moveHorizontal(delta) {
    const r = currentRow()
    if (!r || (!r.shelf && !r.grid) || !Array.isArray(r.items) || r.items.length === 0) return false
    const next = Math.max(0, Math.min(r.items.length - 1, colCursor + (delta > 0 ? 1 : -1)))
    colCursor = next
    return true
  }

  function jumpEdge(toEnd) {
    const idx = toEnd ? Model.lastRow(rows) : Model.firstRow(rows)
    if (idx < 0) return
    cursor = idx
    const r = rows[cursor]
    if (toEnd && r && (r.shelf || r.grid) && Array.isArray(r.items) && r.items.length > 0) {
      colCursor = r.items.length - 1
    } else {
      colCursor = 0
    }
    listView.positionViewAtIndex(cursor, ListView.Contain)
  }

  function activateCurrent() {
    const r = currentRow()
    if (!r) return
    if (r.item) {
      activateItem(r)
    } else if ((r.shelf || r.grid) && Array.isArray(r.items) && r.items.length > 0) {
      const it = r.items[Math.max(0, Math.min(r.items.length - 1, colCursor))]
      if (it) activateItem({ item: it })
    }
  }

  onRowsChanged: {
    if (cursor >= rows.length || cursor < 0 || !Model.isStop(rows[cursor])) {
      cursor = Model.firstRow(rows)
      colCursor = 0
    } else {
      const r = rows[cursor]
      if (r && (r.shelf || r.grid) && Array.isArray(r.items)) {
        colCursor = Math.max(0, Math.min(Math.max(0, r.items.length - 1), colCursor))
      }
    }
  }

  component ArtCard: Item {
    id: artCard
    required property var modelData
    property real artRadius: 10
    property color idleColor: "transparent"
    property bool focused: false
    readonly property bool isHintTarget: true
    function hintActivate() { root.activateItem({ item: modelData }) }

    Rectangle {
      anchors.fill: parent
      radius: 10
      color: artCard.focused
        ? SwampTheme.Palette.selected
        : (cardMouse.containsMouse ? SwampTheme.Palette.fillHover : artCard.idleColor)
      border.width: artCard.focused ? 1 : 0
      border.color: SwampTheme.Palette.accent
      Behavior on color { ColorAnimation { duration: Style.duration(110) } }
    }

    Column {
      anchors.fill: parent
      anchors.margins: 6
      spacing: 5

      UI.RoundedArt {
        width: parent.width
        height: parent.width
        radius: artCard.artRadius
        circle: modelData.kind === "artist"
        source: modelData.thumb || ""
        glyph: modelData.kind === "artist" ? "artist" : "note"
      }

      UI.CrispText {
        width: parent.width
        text: modelData.title || ""
        role: "body"
        font.weight: Font.Bold
        horizontalAlignment: modelData.kind === "artist" ? Text.AlignHCenter : Text.AlignLeft
      }

      UI.CrispText {
        width: parent.width
        text: Model.rowSubtitle(modelData)
        role: "caption"
        horizontalAlignment: modelData.kind === "artist" ? Text.AlignHCenter : Text.AlignLeft
      }
    }

    MouseArea {
      id: cardMouse
      anchors.fill: parent
      hoverEnabled: true
      cursorShape: Qt.PointingHandCursor
      onClicked: root.activateItem({ item: modelData })
    }
  }

  component RowBtn: UI.HitButton {
    glyphSize: 13
    circular: true
    activeFocusOnTab: false
  }

  Component {
    id: headerComp
    Item {
      readonly property var _ldr: parent
      readonly property var row: (_ldr && _ldr.modelData) ? _ldr.modelData : ({})
      UI.CrispText {
        anchors.left: parent.left
        anchors.leftMargin: 6
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 6
        text: parent.row.header || ""
        role: "heading"
      }
      UI.HitButton {
        visible: !!parent.row.more
        anchors.right: parent.right
        anchors.rightMargin: 4
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 2
        label: SwampTheme.Strings.t("row.seeAll")
        onClicked: root.openMore(parent.row.more, parent.row.moreParams || "")
      }
    }
  }

  Component {
    id: shelfComp
    ListView {
      id: shelfList
      readonly property var _ldr: parent
      readonly property int rowIdx: _ldr ? _ldr.index : -1
      topMargin: 4
      bottomMargin: 6
      orientation: ListView.Horizontal
      spacing: 12
      clip: true
      model: (_ldr && _ldr.modelData && _ldr.modelData.items) ? _ldr.modelData.items : []
      Connections {
        target: root
        function onColCursorChanged() {
          if (root.cursor === shelfList.rowIdx && root.colCursor >= 0) {
            shelfList.positionViewAtIndex(root.colCursor, ListView.Contain)
          }
        }
      }
      delegate: ArtCard {
        required property int index
        width: 120
        height: 162
        artRadius: 10
        idleColor: "transparent"
        focused: root.cursor === shelfList.rowIdx && root.colCursor === index
      }
    }
  }

  Component {
    id: gridComp
    Flow {
      id: gridFlow
      readonly property var _ldr: parent
      readonly property int rowIdx: _ldr ? _ldr.index : -1
      readonly property int cols: root.gridCols
      readonly property real cellW: Math.floor((width - spacing * (cols - 1)) / cols)
      topPadding: 4
      spacing: 10
      Repeater {
        model: (gridFlow._ldr && gridFlow._ldr.modelData && gridFlow._ldr.modelData.items)
          ? gridFlow._ldr.modelData.items : []
        delegate: ArtCard {
          required property int index
          width: gridFlow.cellW
          height: gridFlow.cellW + 44
          artRadius: 8
          idleColor: SwampTheme.Palette.fill
          focused: root.cursor === gridFlow.rowIdx && root.colCursor === index
        }
      }
    }
  }

  Component {
    id: itemComp
    Rectangle {
      id: itemRow
      readonly property var _ldr: parent
      readonly property int rowIdx: _ldr ? _ldr.index : -1
      readonly property var row: (_ldr && _ldr.modelData) ? _ldr.modelData : ({})
      readonly property var it: row.item || ({})
      readonly property bool isFocused: root.cursor === rowIdx
      readonly property bool isHintTarget: true
      function hintActivate() {
        root.cursor = rowIdx
        root.activateItem(row)
      }
      radius: 9
      color: isFocused
        ? SwampTheme.Palette.selected
        : (rowHover.hovered ? SwampTheme.Palette.fillHover : (row.current ? SwampTheme.Palette.fill : "transparent"))
      border.width: isFocused ? 1 : 0
      border.color: SwampTheme.Palette.accent

      HoverHandler { id: rowHover }

      MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: itemRow.hintActivate()
      }

      Row {
        anchors.fill: parent
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        spacing: 10

        UI.CrispText {
          visible: typeof itemRow.row.n === "number"
          width: 22
          anchors.verticalCenter: parent.verticalCenter
          horizontalAlignment: Text.AlignRight
          text: itemRow.row.n ? String(itemRow.row.n) : ""
          role: "caption"
        }

        UI.RoundedArt {
          width: 38
          height: 38
          radius: 7
          anchors.verticalCenter: parent.verticalCenter
          circle: itemRow.it.kind === "artist"
          source: itemRow.it.thumb || ""
          glyph: itemRow.it.kind === "artist" ? "artist" : "note"
        }

        Column {
          anchors.verticalCenter: parent.verticalCenter
          width: Math.max(80, parent.width - 60 - (typeof itemRow.row.n === "number" ? 32 : 0) - rightArea.width - 10)
          spacing: 2

          UI.CrispText {
            width: parent.width
            text: itemRow.it.title || ""
            role: "body"
            font.weight: Font.Bold
            color: itemRow.row.current ? SwampTheme.Palette.accent : SwampTheme.Palette.text
          }

          UI.CrispText {
            width: parent.width
            text: Model.labelled(itemRow.row.label || "", Model.rowSubtitle(itemRow.it))
            role: "caption"
          }
        }

        Item {
          id: rightArea
          readonly property bool isOfflineTrack: !!root.svc && !!itemRow.it.videoId && root.svc.isTrackOffline(itemRow.it.videoId)
          readonly property bool showActions: rowHover.hovered || itemRow.isFocused
          anchors.verticalCenter: parent.verticalCenter
          width: showActions ? actionsRow.implicitWidth : (durRow.implicitWidth + 6)
          height: 28

          Row {
            id: durRow
            visible: !rightArea.showActions
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: 6

            UI.Glyph {
              visible: rightArea.isOfflineTrack
              anchors.verticalCenter: parent.verticalCenter
              name: "download"
              size: 12
              color: SwampTheme.Palette.accent
            }

            UI.CrispText {
              anchors.verticalCenter: parent.verticalCenter
              text: itemRow.it.duration > 0 ? Model.fmtTime(itemRow.it.duration) : ""
              role: "caption"
            }
          }

          Row {
            id: actionsRow
            visible: rightArea.showActions
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2

            RowBtn {
              visible: root.queueMode && !itemRow.row.automix && !itemRow.row.current && itemRow.row.queueIndex > 0
              glyph: "up"; tooltip: SwampTheme.Strings.t("row.moveUp")
              onClicked: root.moveQueueItem(itemRow.row.queueIndex, itemRow.row.queueIndex - 1)
            }
            RowBtn {
              visible: root.queueMode && !itemRow.row.automix && !itemRow.row.current
              glyph: "down"; tooltip: SwampTheme.Strings.t("row.moveDown")
              onClicked: root.moveQueueItem(itemRow.row.queueIndex, itemRow.row.queueIndex + 1)
            }
            RowBtn {
              visible: root.queueMode && !itemRow.row.current
              glyph: "close"; tooltip: SwampTheme.Strings.t("row.removeFromQueue")
              onClicked: root.removeQueueItem(itemRow.row.queueIndex, !!itemRow.row.automix)
            }
            RowBtn {
              visible: !!root.svc && !!itemRow.it.offlineCollectionId
              glyph: "close"
              tooltip: SwampTheme.Strings.t("offline.unpin")
              onClicked: root.svc.unpinCollection(itemRow.it.offlineCollectionId)
            }
            RowBtn {
              visible: !!root.svc && !!itemRow.it.videoId
              glyph: rightArea.isOfflineTrack ? "check" : "download"
              tooltip: rightArea.isOfflineTrack
                ? SwampTheme.Strings.t("row.unpinOffline")
                : SwampTheme.Strings.t("row.pinOffline")
              onClicked: {
                if (rightArea.isOfflineTrack) root.svc.unpinTrack(itemRow.it.videoId)
                else root.svc.pinTrack(itemRow.it)
              }
            }
            RowBtn {
              visible: !root.queueMode && !!root.svc && !!itemRow.it.videoId
              glyph: "play-next"; tooltip: SwampTheme.Strings.t("row.playNext")
              onClicked: root.svc.queueAdd({ videoId: itemRow.it.videoId, mode: "next" })
            }
            RowBtn {
              visible: !root.queueMode && !!root.svc && !!itemRow.it.videoId
              glyph: "plus"; tooltip: SwampTheme.Strings.t("row.addToQueue")
              onClicked: root.svc.queueAdd({ videoId: itemRow.it.videoId, mode: "end" })
            }
            RowBtn {
              visible: !!itemRow.it.videoId
              glyph: "playlist-add"; tooltip: SwampTheme.Strings.t("row.saveToPlaylist")
              onClicked: root.saveToPlaylistItem(itemRow.it)
            }
            RowBtn {
              visible: !root.queueMode && !!root.svc && (!!itemRow.it.videoId || !!itemRow.it.radio)
              glyph: "radio"; tooltip: SwampTheme.Strings.t("row.startRadio")
              onClicked: root.svc.startRadio(itemRow.it.radio || { videoId: itemRow.it.videoId })
            }
          }
        }
      }
    }
  }

  ListView {
    id: listView
    anchors.fill: parent
    clip: true
    spacing: 2
    model: root.rows
    boundsBehavior: Flickable.StopAtBounds

    delegate: Loader {
      required property int index
      required property var modelData
      readonly property var _item: item

      width: listView.width
      height: {
        if (!modelData) return 0
        if (modelData.header) return 34
        if (modelData.shelf) return 174
        if (modelData.grid) return _item ? (_item.implicitHeight + 12) : 120
        return 54
      }
      sourceComponent: {
        if (!modelData) return null
        if (modelData.header) return headerComp
        if (modelData.shelf) return shelfComp
        if (modelData.grid) return gridComp
        if (modelData.item) return itemComp
        return null
      }
    }
  }

  // Loading & empty states
  UI.ProgressRing {
    anchors.centerIn: parent
    loading: true
    visible: root.loading && root.rows.length === 0
    width: 28
    height: 28
    color: SwampTheme.Palette.accent
  }

  Column {
    anchors.centerIn: parent
    visible: !root.loading && root.rows.length === 0
    spacing: 10

    UI.CrispText {
      anchors.horizontalCenter: parent.horizontalCenter
      text: root.emptyText
      role: root.emptyActionLabel ? "title" : "meta"
    }

    UI.HitButton {
      visible: root.emptyActionLabel !== ""
      anchors.horizontalCenter: parent.horizontalCenter
      label: root.emptyActionLabel
      solid: true
      onClicked: root.emptyActionClicked()
    }
  }
}
