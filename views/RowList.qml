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
  property int cursor: -1
  property bool queueMode: false
  property bool loading: false
  property string emptyText: "Nothing here yet"

  signal activateItem(var row)
  signal openMore(string browseId, string params)
  signal playNextItem(var item)
  signal addToQueueItem(var item)
  signal saveToPlaylistItem(var item)
  signal radioItem(var item)
  signal moveQueueItem(int fromIdx, int toIdx)
  signal removeQueueItem(int idx, bool automix)

  function moveCursor(delta) {
    const next = Model.moveCursor(rows, cursor, delta)
    if (next >= 0) {
      cursor = next
      listView.positionViewAtIndex(cursor, ListView.Contain)
    }
  }

  function activateCurrent() {
    if (cursor >= 0 && cursor < rows.length && rows[cursor] && rows[cursor].item) {
      activateItem(rows[cursor])
    }
  }

  onRowsChanged: {
    if (cursor >= rows.length || (cursor >= 0 && (!rows[cursor] || !rows[cursor].item))) {
      cursor = Model.firstRow(rows)
    }
  }

  component ArtCard: Item {
    required property var modelData
    property real artRadius: 10
    property color idleColor: "transparent"

    Rectangle {
      anchors.fill: parent
      radius: 10
      color: cardMouse.containsMouse ? SwampTheme.Palette.fillHover : parent.idleColor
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
          label: "See all"
          onClicked: root.openMore(rowDelegate.modelData.more, rowDelegate.modelData.moreParams || "")
        }
      }

      // ---- Horizontal Artwork Shelf ----
      ListView {
        visible: rowDelegate.isShelf
        anchors.fill: parent
        anchors.topMargin: 4
        anchors.bottomMargin: 6
        orientation: ListView.Horizontal
        spacing: 12
        clip: true
        model: rowDelegate.isShelf ? (rowDelegate.modelData.items || []) : []
        delegate: ArtCard { width: 120; height: 162; artRadius: 10; idleColor: "transparent" }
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

        readonly property int cols: Math.max(3, Math.floor((width + spacing) / 138))
        readonly property real cellW: Math.floor((width - spacing * (cols - 1)) / cols)

        Repeater {
          model: rowDelegate.isGrid ? (rowDelegate.modelData.items || []) : []
          delegate: ArtCard { width: gridFlow.cellW; height: gridFlow.cellW + 44; artRadius: 8; idleColor: SwampTheme.Palette.fill }
        }
      }

      // ---- Track / Standard Item Row ----
      Rectangle {
        visible: rowDelegate.isItem
        anchors.fill: parent
        anchors.topMargin: 1
        anchors.bottomMargin: 1
        radius: 9
        color: {
          if (rowDelegate.isFocused) return SwampTheme.Palette.selected
          if (itemMouse.containsMouse) return SwampTheme.Palette.fillHover
          if (rowDelegate.isItem && rowDelegate.modelData.current) return SwampTheme.Palette.fill
          return "transparent"
        }
        border.width: rowDelegate.isFocused ? 1 : 0
        border.color: SwampTheme.Palette.accent

        MouseArea {
          id: itemMouse
          anchors.fill: parent
          hoverEnabled: true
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

          // Right side: hover actions OR duration
          Item {
            id: rightArea
            anchors.verticalCenter: parent.verticalCenter
            width: (itemMouse.containsMouse || rowDelegate.isFocused) ? actionsRow.implicitWidth : durText.implicitWidth + 6
            height: 28

            UI.CrispText {
              id: durText
              visible: !(itemMouse.containsMouse || rowDelegate.isFocused)
              anchors.right: parent.right
              anchors.verticalCenter: parent.verticalCenter
              text: (rowDelegate.isItem && rowDelegate.modelData.item.duration > 0)
                ? Model.fmtTime(rowDelegate.modelData.item.duration)
                : ""
              role: "caption"
            }

            Row {
              id: actionsRow
              visible: itemMouse.containsMouse || rowDelegate.isFocused
              anchors.right: parent.right
              anchors.verticalCenter: parent.verticalCenter
              spacing: 2

              RowBtn {
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.automix && !rowDelegate.modelData.current && rowDelegate.modelData.queueIndex > 0
                glyph: "up"; tooltip: "Move up"
                onClicked: root.moveQueueItem(rowDelegate.modelData.queueIndex, rowDelegate.modelData.queueIndex - 1)
              }
              RowBtn {
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.automix && !rowDelegate.modelData.current
                glyph: "down"; tooltip: "Move down"
                onClicked: root.moveQueueItem(rowDelegate.modelData.queueIndex, rowDelegate.modelData.queueIndex + 1)
              }
              RowBtn {
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.current
                glyph: "close"; tooltip: "Remove from queue"
                onClicked: root.removeQueueItem(rowDelegate.modelData.queueIndex, !!rowDelegate.modelData.automix)
              }
              RowBtn {
                visible: !root.queueMode && rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "play-next"; tooltip: "Play next"
                onClicked: root.playNextItem(rowDelegate.modelData.item)
              }
              RowBtn {
                visible: !root.queueMode && rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "plus"; tooltip: "Add to queue"
                onClicked: root.addToQueueItem(rowDelegate.modelData.item)
              }
              RowBtn {
                visible: rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "playlist-add"; tooltip: "Save to playlist"
                onClicked: root.saveToPlaylistItem(rowDelegate.modelData.item)
              }
              RowBtn {
                visible: !root.queueMode && rowDelegate.isItem && (!!rowDelegate.modelData.item.videoId || !!rowDelegate.modelData.item.radio)
                glyph: "radio"; tooltip: "Start radio"
                onClicked: root.radioItem(rowDelegate.modelData.item)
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
