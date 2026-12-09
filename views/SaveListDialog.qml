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

  signal closed()

  visible: track !== null
  color: Qt.rgba(0, 0, 0, 0.52)
  radius: 16

  function openFor(item) {
    if (!item || !item.videoId || !svc) return
    track = item
    playlists = []
    statusNote = ""
    duplicatePlaylistId = ""
    duplicateTitle = ""
    loading = true
    Qt.callLater(function() { newTitleInput.forceActiveFocus() })
    svc.fetchPlaylistOptions(item.videoId, function(ok, data, err) {
      root.loading = false
      if (ok && data && Array.isArray(data.playlists)) {
        root.playlists = data.playlists
      } else {
        root.statusNote = err || SwampTheme.Strings.t("saveList.loadError")
      }
    })
  }

  function addTo(playlistId, title, force) {
    if (!svc || !track) return
    statusNote = SwampTheme.Strings.t("saveList.saving")
    duplicatePlaylistId = ""
    svc.addToPlaylist(playlistId, track.videoId, force, function(ok, data, err) {
      if (!ok) {
        root.statusNote = err || SwampTheme.Strings.t("saveList.addError")
      } else if (data && data.duplicate) {
        root.duplicatePlaylistId = playlistId
        root.duplicateTitle = title
        root.statusNote = SwampTheme.Strings.t("saveList.duplicate").arg(title)
      } else {
        root.statusNote = SwampTheme.Strings.t("saveList.saved").arg(title)
        closeDelay.restart()
      }
    })
  }

  function createNew() {
    const name = newTitleInput.text.trim()
    if (!name || !svc || !track) return
    statusNote = SwampTheme.Strings.t("saveList.creating")
    svc.createPlaylist(name, [track.videoId], function(ok, data, err) {
      if (ok) {
        newTitleInput.text = ""
        root.statusNote = SwampTheme.Strings.t("saveList.created").arg(name)
        closeDelay.restart()
      } else {
        root.statusNote = err || SwampTheme.Strings.t("saveList.createError")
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
            text: SwampTheme.Strings.t("saveList.title")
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
            activeFocusOnTab: true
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
              text: SwampTheme.Strings.t("saveList.newPlaceholder")
              role: "caption"
            }
          }
        }

        UI.HitButton {
          id: createBtn
          label: SwampTheme.Strings.t("saveList.create")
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
          label: SwampTheme.Strings.t("saveList.addAnyway")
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
          id: plItem
          required property var modelData
          activeFocusOnTab: root.visible
          width: ListView.view.width
          height: 40
          radius: 8
          color: plItem.activeFocus ? SwampTheme.Palette.selected : (plMouse.containsMouse ? SwampTheme.Palette.fillHover : SwampTheme.Palette.fill)
          border.width: plItem.activeFocus ? 2 : 0
          border.color: SwampTheme.Palette.accent
          Keys.onReturnPressed: function(event) { root.addTo(modelData.playlistId, modelData.title, false); event.accepted = true }
          Keys.onEnterPressed: function(event) { root.addTo(modelData.playlistId, modelData.title, false); event.accepted = true }
          Keys.onSpacePressed: function(event) { root.addTo(modelData.playlistId, modelData.title, false); event.accepted = true }
          Keys.onEscapePressed: function(event) { root.track = null; root.closed(); event.accepted = true }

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
