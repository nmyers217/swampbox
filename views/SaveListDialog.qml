import QtQuick
import qs.Commons
import "../theme" as SwampTheme
import "../ui" as UI

// Inline overlay dialog to save a track to an existing playlist (with duplicate check + force)
// or create a brand-new private playlist containing the track.
Rectangle {
  id: root

  property var svc: null
  property var track: null
  property var playlists: []
  property bool loading: false
  property string statusNote: ""
  property string duplicatePlaylistId: ""
  property string duplicateTitle: ""
  property int cursor: 0

  signal closed()

  visible: track !== null
  color: Qt.rgba(0, 0, 0, 0.52)
  radius: 16

  function handleKey(event) {
    const k = event.key
    if (k === Qt.Key_Tab || k === Qt.Key_Backtab) {
      if (newTitleInput.activeFocus) {
        newTitleInput.focus = false
        return true
      }
      newTitleInput.forceActiveFocus()
      return true
    }
    if (newTitleInput.activeFocus) return false
    if (k === Qt.Key_Up || k === Qt.Key_K) {
      if (playlists.length > 0) {
        cursor = Math.max(0, cursor - 1)
        plList.positionViewAtIndex(cursor, ListView.Contain)
      }
      return true
    }
    if (k === Qt.Key_Down || k === Qt.Key_J) {
      if (playlists.length > 0) {
        cursor = Math.min(playlists.length - 1, cursor + 1)
        plList.positionViewAtIndex(cursor, ListView.Contain)
      }
      return true
    }
    if (k === Qt.Key_Return || k === Qt.Key_Enter) {
      if (duplicatePlaylistId !== "") {
        addTo(duplicatePlaylistId, duplicateTitle, true)
      } else if (cursor >= 0 && cursor < playlists.length) {
        const pl = playlists[cursor]
        if (pl) addTo(pl.playlistId, pl.title, false)
      }
      return true
    }
    return false
  }

  function openFor(item) {
    if (!item || !item.videoId || !svc) return
    track = item
    playlists = []
    cursor = 0
    statusNote = ""
    duplicatePlaylistId = ""
    duplicateTitle = ""
    loading = true
    svc.fetchPlaylistOptions(item.videoId, function(ok, data, err) {
      root.loading = false
      if (ok && data && Array.isArray(data.playlists)) {
        root.playlists = data.playlists
      } else {
        root.statusNote = err || "Could not load playlists"
      }
    })
  }

  function addTo(playlistId, title, force) {
    if (!svc || !track) return
    statusNote = "Saving…"
    duplicatePlaylistId = ""
    svc.addToPlaylist(playlistId, track.videoId, force, function(ok, data, err) {
      if (!ok) {
        root.statusNote = err || "Failed to add"
      } else if (data && data.duplicate) {
        root.duplicatePlaylistId = playlistId
        root.duplicateTitle = title
        root.statusNote = "Already in \"" + title + "\""
      } else {
        root.statusNote = "Saved to \"" + title + "\""
        closeDelay.restart()
      }
    })
  }

  function createNew() {
    const name = newTitleInput.text.trim()
    if (!name || !svc || !track) return
    statusNote = "Creating playlist…"
    svc.createPlaylist(name, [track.videoId], function(ok, data, err) {
      if (ok) {
        newTitleInput.text = ""
        root.statusNote = "Created \"" + name + "\" & saved track"
        closeDelay.restart()
      } else {
        root.statusNote = err || "Could not create playlist"
      }
    })
  }

  Timer {
    id: closeDelay
    interval: 900
    onTriggered: {
      root.track = null
      root.closed()
    }
  }

  MouseArea {
    anchors.fill: parent
    onClicked: {
      root.track = null
      root.closed()
    }
  }

  Rectangle {
    anchors.centerIn: parent
    width: Math.min(parent.width - 48, 380)
    height: Math.min(parent.height - 48, 400)
    radius: 14
    color: SwampTheme.Palette.card
    border.width: 1
    border.color: SwampTheme.Palette.outline

    MouseArea { anchors.fill: parent }

    Column {
      anchors.fill: parent
      anchors.margins: 14
      spacing: 10

      Row {
        width: parent.width
        spacing: 8

        Column {
          width: parent.width - closeDlgBtn.implicitWidth - 8
          spacing: 2

          UI.CrispText {
            width: parent.width
            text: "Save to Playlist"
            role: "heading"
          }
          UI.CrispText {
            width: parent.width
            text: root.track ? (root.track.title || "") : ""
            role: "caption"
          }
        }

        UI.HitButton {
          id: closeDlgBtn
          glyph: "close"
          glyphSize: 14
          circular: true
          onClicked: {
            root.track = null
            root.closed()
          }
        }
      }

      // Create new playlist row
      Row {
        width: parent.width
        spacing: 6

        Rectangle {
          width: parent.width - createBtn.implicitWidth - 6
          height: 32
          radius: 8
          color: SwampTheme.Palette.fill
          border.width: 1
          border.color: newTitleInput.activeFocus ? SwampTheme.Palette.accent : SwampTheme.Palette.hairline

          TextInput {
            id: newTitleInput
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            verticalAlignment: TextInput.AlignVCenter
            color: SwampTheme.Palette.text
            font.family: Style.fontFamily
            font.pixelSize: Math.max(12, Style.font.body)
            renderType: Text.NativeRendering
            font.hintingPreference: Font.PreferVerticalHinting
            selectByMouse: true
            clip: true
            onAccepted: root.createNew()
            Keys.onEscapePressed: function(event) {
              root.track = null
              root.closed()
              event.accepted = true
            }

            UI.CrispText {
              anchors.fill: parent
              verticalAlignment: Text.AlignVCenter
              visible: newTitleInput.text === ""
              text: "New playlist name…"
              role: "caption"
            }
          }
        }

        UI.HitButton {
          id: createBtn
          label: "Create"
          solid: newTitleInput.text.trim() !== ""
          onClicked: root.createNew()
        }
      }

      // Status / duplicate prompt
      Row {
        visible: root.statusNote !== ""
        width: parent.width
        spacing: 8

        UI.CrispText {
          anchors.verticalCenter: parent.verticalCenter
          width: parent.width - (forceBtn.visible ? forceBtn.implicitWidth + 8 : 0)
          text: root.statusNote
          role: "caption"
          color: SwampTheme.Palette.accent
        }

        UI.HitButton {
          id: forceBtn
          visible: root.duplicatePlaylistId !== ""
          label: "Add anyway"
          solid: true
          onClicked: root.addTo(root.duplicatePlaylistId, root.duplicateTitle, true)
        }
      }

      // Playlists list
      ListView {
        id: plList
        width: parent.width
        height: Math.max(100, parent.height - 130)
        clip: true
        spacing: 4
        model: root.playlists

        delegate: Rectangle {
          required property int index
          required property var modelData
          readonly property bool focused: !newTitleInput.activeFocus && root.cursor === index
          width: ListView.view.width
          height: 40
          radius: 8
          color: focused ? SwampTheme.Palette.selected : (plMouse.containsMouse ? SwampTheme.Palette.fillHover : SwampTheme.Palette.fill)
          border.width: focused ? 1 : 0
          border.color: SwampTheme.Palette.accent

          Row {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            spacing: 8

            UI.Glyph {
              anchors.verticalCenter: parent.verticalCenter
              name: modelData.hasTrack ? "check" : "playlist-add"
              size: 15
              color: modelData.hasTrack ? SwampTheme.Palette.accent : SwampTheme.Palette.secondary
            }

            Column {
              anchors.verticalCenter: parent.verticalCenter
              width: parent.width - 26
              spacing: 1

              UI.CrispText {
                width: parent.width
                text: modelData.title || ""
                role: "body"
                font.weight: Font.Bold
              }
              UI.CrispText {
                width: parent.width
                visible: text !== ""
                text: modelData.count || ""
                role: "caption"
              }
            }
          }

          MouseArea {
            id: plMouse
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.addTo(modelData.playlistId, modelData.title, false)
          }
        }
      }
    }
  }
}
