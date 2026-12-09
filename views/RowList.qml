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

  signal activateItem(var row)
  signal openMore(string browseId, string params)
  signal saveToPlaylistItem(var item)
  signal moveQueueItem(int fromIdx, int toIdx)
  signal removeQueueItem(int idx, bool automix)

  activeFocusOnTab: visible && rows.length > 0

  readonly property int gridCols: Math.max(3, Math.floor((listView.width + 10) / 138))

  function currentRow() {
    return (cursor >= 0 && cursor < rows.length) ? rows[cursor] : null
  }

  function currentItem() {
    const r = currentRow()
    if (!r) return null
    if (r.item) return r.item
    if ((r.shelf || r.grid) && Array.isArray(r.items) && r.items.length > 0) {
      return r.items[Math.max(0, Math.min(r.items.length - 1, colCursor))]
    }
    return null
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
    required property var modelData
    property real artRadius: 10
    property color idleColor: "transparent"
    property bool focused: false
    readonly property bool isHintTarget: true
    function hintActivate() { root.activateItem({ item: modelData }) }

    Rectangle {
      anchors.fill: parent
      radius: 10
      color: parent.focused
        ? SwampTheme.Palette.selected
        : (cardMouse.containsMouse ? SwampTheme.Palette.fillHover : parent.idleColor)
      border.width: parent.focused ? 1 : 0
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
        radius: parent.parent.artRadius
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

  ListView {
    id: listView
    anchors.fill: parent
    clip: true
    spacing: 2
    model: root.rows
    boundsBehavior: Flickable.StopAtBounds

    delegate: Item {
      id: rowDelegate
      required property int index
      required property var modelData

      readonly property bool isHeader: !!modelData && !!modelData.header
      readonly property bool isShelf: !!modelData && modelData.shelf === true
      readonly property bool isGrid: !!modelData && modelData.grid === true
      readonly property bool isItem: !!modelData && !!modelData.item
      readonly property bool isFocused: isItem && root.cursor === index

      width: listView.width
      height: {
        if (isHeader) return 34
        if (isShelf) return 174
        if (isGrid) return gridFlow.implicitHeight + 12
        return 54
      }

      // ---- Section Header ----
      Item {
        visible: rowDelegate.isHeader
        anchors.fill: parent

        UI.CrispText {
          anchors.left: parent.left
          anchors.leftMargin: 6
          anchors.bottom: parent.bottom
          anchors.bottomMargin: 6
          text: rowDelegate.isHeader ? rowDelegate.modelData.header : ""
          role: "heading"
        }

        UI.HitButton {
          visible: rowDelegate.isHeader && !!rowDelegate.modelData.more
          anchors.right: parent.right
          anchors.rightMargin: 4
          anchors.bottom: parent.bottom
          anchors.bottomMargin: 2
          label: SwampTheme.Strings.t("row.seeAll")
          onClicked: root.openMore(rowDelegate.modelData.more, rowDelegate.modelData.moreParams || "")
        }
      }

      // ---- Horizontal Artwork Shelf ----
      ListView {
        id: shelfList
        visible: rowDelegate.isShelf
        anchors.fill: parent
        anchors.topMargin: 4
        anchors.bottomMargin: 6
        orientation: ListView.Horizontal
        spacing: 12
        clip: true
        model: rowDelegate.isShelf ? (rowDelegate.modelData.items || []) : []
        Connections {
          target: root
          function onColCursorChanged() {
            if (rowDelegate.isShelf && root.cursor === rowDelegate.index && root.colCursor >= 0) {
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
          focused: root.cursor === rowDelegate.index && root.colCursor === index
        }
      }

      // ---- Wrapping Artwork Grid (Library) ----
      Flow {
        id: gridFlow
        visible: rowDelegate.isGrid
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.topMargin: 4
        spacing: 10

        readonly property int cols: root.gridCols
        readonly property real cellW: Math.floor((width - spacing * (cols - 1)) / cols)

        Repeater {
          model: rowDelegate.isGrid ? (rowDelegate.modelData.items || []) : []
          delegate: ArtCard {
            required property int index
            width: gridFlow.cellW
            height: gridFlow.cellW + 44
            artRadius: 8
            idleColor: SwampTheme.Palette.fill
            focused: root.cursor === rowDelegate.index && root.colCursor === index
          }
        }
      }

      // ---- Track / Standard Item Row ----
      Rectangle {
        visible: rowDelegate.isItem
        readonly property bool isHintTarget: rowDelegate.isItem
        function hintActivate() {
          root.cursor = rowDelegate.index
          root.activateItem(rowDelegate.modelData)
        }
        anchors.fill: parent
        anchors.topMargin: 1
        anchors.bottomMargin: 1
        radius: 9
        color: {
          if (rowDelegate.isFocused) return SwampTheme.Palette.selected
          if (rowHover.hovered) return SwampTheme.Palette.fillHover
          if (rowDelegate.isItem && rowDelegate.modelData.current) return SwampTheme.Palette.fill
          return "transparent"
        }
        border.width: rowDelegate.isFocused ? 1 : 0
        border.color: SwampTheme.Palette.accent

        HoverHandler {
          id: rowHover
        }

        MouseArea {
          id: itemMouse
          anchors.fill: parent
          cursorShape: Qt.PointingHandCursor
          onClicked: {
            root.cursor = rowDelegate.index
            root.activateItem(rowDelegate.modelData)
          }
        }

        Row {
          anchors.fill: parent
          anchors.leftMargin: 8
          anchors.rightMargin: 8
          spacing: 10

          // Optional track number
          UI.CrispText {
            visible: rowDelegate.isItem && typeof rowDelegate.modelData.n === "number"
            width: 22
            anchors.verticalCenter: parent.verticalCenter
            horizontalAlignment: Text.AlignRight
            text: (rowDelegate.isItem && rowDelegate.modelData.n) ? String(rowDelegate.modelData.n) : ""
            role: "caption"
          }

          UI.RoundedArt {
            width: 38
            height: 38
            radius: 7
            anchors.verticalCenter: parent.verticalCenter
            circle: rowDelegate.isItem && rowDelegate.modelData.item.kind === "artist"
            source: rowDelegate.isItem ? (rowDelegate.modelData.item.thumb || "") : ""
            glyph: (rowDelegate.isItem && rowDelegate.modelData.item.kind === "artist") ? "artist" : "note"
          }

          Column {
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(80, parent.width - 60 - (rowDelegate.isItem && typeof rowDelegate.modelData.n === "number" ? 32 : 0) - rightArea.width - 10)
            spacing: 2

            UI.CrispText {
              width: parent.width
              text: rowDelegate.isItem ? (rowDelegate.modelData.item.title || "") : ""
              role: "body"
              font.weight: Font.Bold
              color: (rowDelegate.isItem && rowDelegate.modelData.current)
                ? SwampTheme.Palette.accent
                : SwampTheme.Palette.text
            }

            UI.CrispText {
              width: parent.width
              text: rowDelegate.isItem
                ? Model.labelled(rowDelegate.modelData.label || "", Model.rowSubtitle(rowDelegate.modelData.item))
                : ""
              role: "caption"
            }
          }

          // Right side: hover actions OR offline badge + duration
          Item {
            id: rightArea
            readonly property bool isOfflineTrack: !!root.svc && rowDelegate.isItem && !!rowDelegate.modelData.item.videoId && root.svc.isTrackOffline(rowDelegate.modelData.item.videoId)
            readonly property bool showActions: rowHover.hovered || rowDelegate.isFocused
            anchors.verticalCenter: parent.verticalCenter
            width: showActions
              ? actionsRow.implicitWidth
              : (durRow.implicitWidth + 6)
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
                id: durText
                anchors.verticalCenter: parent.verticalCenter
                text: (rowDelegate.isItem && rowDelegate.modelData.item.duration > 0)
                  ? Model.fmtTime(rowDelegate.modelData.item.duration)
                  : ""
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
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.automix && !rowDelegate.modelData.current && rowDelegate.modelData.queueIndex > 0
                glyph: "up"; tooltip: SwampTheme.Strings.t("row.moveUp")
                onClicked: root.moveQueueItem(rowDelegate.modelData.queueIndex, rowDelegate.modelData.queueIndex - 1)
              }
              RowBtn {
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.automix && !rowDelegate.modelData.current
                glyph: "down"; tooltip: SwampTheme.Strings.t("row.moveDown")
                onClicked: root.moveQueueItem(rowDelegate.modelData.queueIndex, rowDelegate.modelData.queueIndex + 1)
              }
              RowBtn {
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.current
                glyph: "close"; tooltip: SwampTheme.Strings.t("row.removeFromQueue")
                onClicked: root.removeQueueItem(rowDelegate.modelData.queueIndex, !!rowDelegate.modelData.automix)
              }
              RowBtn {
                visible: !!root.svc && rowDelegate.isItem && !!rowDelegate.modelData.item.offlineCollectionId
                glyph: "close"
                tooltip: SwampTheme.Strings.t("offline.unpin")
                onClicked: root.svc.unpinCollection(rowDelegate.modelData.item.offlineCollectionId)
              }
              RowBtn {
                visible: !!root.svc && rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: rightArea.isOfflineTrack ? "check" : "download"
                tooltip: rightArea.isOfflineTrack
                  ? SwampTheme.Strings.t("row.unpinOffline")
                  : SwampTheme.Strings.t("row.pinOffline")
                onClicked: {
                  const it = rowDelegate.modelData.item
                  if (rightArea.isOfflineTrack) root.svc.unpinTrack(it.videoId)
                  else root.svc.pinTrack(it)
                }
              }
              RowBtn {
                visible: !root.queueMode && !!root.svc && rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "play-next"; tooltip: SwampTheme.Strings.t("row.playNext")
                onClicked: root.svc.queueAdd({ videoId: rowDelegate.modelData.item.videoId, mode: "next" })
              }
              RowBtn {
                visible: !root.queueMode && !!root.svc && rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "plus"; tooltip: SwampTheme.Strings.t("row.addToQueue")
                onClicked: root.svc.queueAdd({ videoId: rowDelegate.modelData.item.videoId, mode: "end" })
              }
              RowBtn {
                visible: rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "playlist-add"; tooltip: SwampTheme.Strings.t("row.saveToPlaylist")
                onClicked: root.saveToPlaylistItem(rowDelegate.modelData.item)
              }
              RowBtn {
                visible: !root.queueMode && !!root.svc && rowDelegate.isItem && (!!rowDelegate.modelData.item.videoId || !!rowDelegate.modelData.item.radio)
                glyph: "radio"; tooltip: SwampTheme.Strings.t("row.startRadio")
                onClicked: root.svc.startRadio(rowDelegate.modelData.item.radio || { videoId: rowDelegate.modelData.item.videoId })
              }
            }
          }
        }
      }
    }
  }

  // Loading & empty states
  UI.LoadingRing {
    anchors.centerIn: parent
    visible: root.loading && root.rows.length === 0
    width: 28
    height: 28
    color: SwampTheme.Palette.accent
  }

  UI.CrispText {
    anchors.centerIn: parent
    visible: !root.loading && root.rows.length === 0
    text: root.emptyText
    role: "meta"
  }
}
