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

        delegate: Item {
          id: shelfCard
          required property var modelData
          width: 120
          height: 162

          Rectangle {
            anchors.fill: parent
            radius: 10
            color: shelfMouse.containsMouse ? SwampTheme.Palette.fillHover : "transparent"
            Behavior on color { ColorAnimation { duration: Style.duration(110) } }
          }

          Column {
            anchors.fill: parent
            anchors.margins: 6
            spacing: 6

            UI.RoundedArt {
              width: 108
              height: 108
              radius: 10
              circle: shelfCard.modelData.kind === "artist"
              source: shelfCard.modelData.thumb || ""
              glyph: shelfCard.modelData.kind === "artist" ? "artist" : "note"
            }

            UI.CrispText {
              width: parent.width
              text: shelfCard.modelData.title || ""
              role: "body"
              font.weight: Font.Bold
              horizontalAlignment: shelfCard.modelData.kind === "artist" ? Text.AlignHCenter : Text.AlignLeft
            }

            UI.CrispText {
              width: parent.width
              text: Model.rowSubtitle(shelfCard.modelData)
              role: "caption"
              horizontalAlignment: shelfCard.modelData.kind === "artist" ? Text.AlignHCenter : Text.AlignLeft
            }
          }

          MouseArea {
            id: shelfMouse
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.activateItem({ item: shelfCard.modelData })
          }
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

        readonly property int cols: Math.max(3, Math.floor((width + spacing) / 138))
        readonly property real cellW: Math.floor((width - spacing * (cols - 1)) / cols)

        Repeater {
          model: rowDelegate.isGrid ? (rowDelegate.modelData.items || []) : []
          delegate: Item {
            id: gridCard
            required property var modelData
            width: gridFlow.cellW
            height: gridFlow.cellW + 44

            Rectangle {
              anchors.fill: parent
              radius: 10
              color: gridMouse.containsMouse ? SwampTheme.Palette.fillHover : SwampTheme.Palette.fill
              Behavior on color { ColorAnimation { duration: Style.duration(110) } }
            }

            Column {
              anchors.fill: parent
              anchors.margins: 6
              spacing: 5

              UI.RoundedArt {
                width: parent.width
                height: parent.width
                radius: 8
                circle: gridCard.modelData.kind === "artist"
                source: gridCard.modelData.thumb || ""
                glyph: gridCard.modelData.kind === "artist" ? "artist" : "note"
              }

              UI.CrispText {
                width: parent.width
                text: gridCard.modelData.title || ""
                role: "body"
                font.weight: Font.Bold
                horizontalAlignment: gridCard.modelData.kind === "artist" ? Text.AlignHCenter : Text.AlignLeft
              }

              UI.CrispText {
                width: parent.width
                text: Model.rowSubtitle(gridCard.modelData)
                role: "caption"
                horizontalAlignment: gridCard.modelData.kind === "artist" ? Text.AlignHCenter : Text.AlignLeft
              }
            }

            MouseArea {
              id: gridMouse
              anchors.fill: parent
              hoverEnabled: true
              cursorShape: Qt.PointingHandCursor
              onClicked: root.activateItem({ item: gridCard.modelData })
            }
          }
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

              // Queue reorder & remove buttons
              UI.HitButton {
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.automix && !rowDelegate.modelData.current && rowDelegate.modelData.queueIndex > 0
                glyph: "up"
                glyphSize: 13
                circular: true
                tooltip: "Move up"
                onClicked: root.moveQueueItem(rowDelegate.modelData.queueIndex, rowDelegate.modelData.queueIndex - 1)
              }
              UI.HitButton {
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.automix && !rowDelegate.modelData.current
                glyph: "down"
                glyphSize: 13
                circular: true
                tooltip: "Move down"
                onClicked: root.moveQueueItem(rowDelegate.modelData.queueIndex, rowDelegate.modelData.queueIndex + 1)
              }
              UI.HitButton {
                visible: root.queueMode && rowDelegate.isItem && !rowDelegate.modelData.current
                glyph: "close"
                glyphSize: 13
                circular: true
                tooltip: "Remove from queue"
                onClicked: root.removeQueueItem(rowDelegate.modelData.queueIndex, !!rowDelegate.modelData.automix)
              }

              // Track actions (outside queue mode)
              UI.HitButton {
                visible: !root.queueMode && rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "play-next"
                glyphSize: 13
                circular: true
                tooltip: "Play next"
                onClicked: root.playNextItem(rowDelegate.modelData.item)
              }
              UI.HitButton {
                visible: !root.queueMode && rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "plus"
                glyphSize: 13
                circular: true
                tooltip: "Add to queue"
                onClicked: root.addToQueueItem(rowDelegate.modelData.item)
              }
              UI.HitButton {
                visible: rowDelegate.isItem && !!rowDelegate.modelData.item.videoId
                glyph: "playlist-add"
                glyphSize: 13
                circular: true
                tooltip: "Save to playlist"
                onClicked: root.saveToPlaylistItem(rowDelegate.modelData.item)
              }
              UI.HitButton {
                visible: !root.queueMode && rowDelegate.isItem && (!!rowDelegate.modelData.item.videoId || !!rowDelegate.modelData.item.radio)
                glyph: "radio"
                glyphSize: 13
                circular: true
                tooltip: "Start radio"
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
