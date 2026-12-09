import QtQuick
import qs.Commons
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Synced timed lyrics (click any line to seek, auto-scrolls with playback) with plain-text fallback.
Item {
  id: root

  property var svc: null
  property bool active: false

  property string loadedVideoId: ""
  property string kind: "none"
  property var lines: []
  property string plainBody: ""
  property string sourceText: ""
  property bool loading: false
  property int cursor: -1

  activeFocusOnTab: visible && (kind === "timed" || kind === "plain")

  readonly property int activeLine: (kind === "timed" && svc)
    ? Model.lyricIndex(lines, svc.livePosition * 1000)
    : -1

  function moveCursor(delta) {
    if (kind === "timed" && lines.length > 0) {
      const base = cursor >= 0 ? cursor : Math.max(0, activeLine)
      cursor = Math.max(0, Math.min(lines.length - 1, base + delta))
      timedList.positionViewAtIndex(cursor, ListView.Contain)
    } else if (kind === "plain") {
      const maxY = Math.max(0, plainFlick.contentHeight - plainFlick.height)
      plainFlick.contentY = Math.max(0, Math.min(maxY, plainFlick.contentY + delta * 48))
    }
  }

  function jumpEdge(toEnd) {
    if (kind === "timed" && lines.length > 0) {
      cursor = toEnd ? lines.length - 1 : 0
      timedList.positionViewAtIndex(cursor, ListView.Contain)
    } else if (kind === "plain") {
      plainFlick.contentY = toEnd ? Math.max(0, plainFlick.contentHeight - plainFlick.height) : 0
    }
  }

  function activateCurrent() {
    if (kind === "timed" && cursor >= 0 && cursor < lines.length && svc) {
      const line = lines[cursor]
      if (line && line.t >= 0) {
        svc.seek(line.t / 1000)
        cursor = -1
      }
    }
  }

  function fetchForCurrent() {
    if (!svc || !svc.engineReady || !svc.hasTrack) {
      loadedVideoId = ""
      kind = "none"
      lines = []
      plainBody = ""
      sourceText = ""
      return
    }
    const vid = svc.player.videoId
    if (!vid || vid === loadedVideoId) return
    loadedVideoId = vid
    loading = true
    svc.rpc("lyrics", { videoId: vid }, function(ok, data) {
      if (vid !== root.loadedVideoId) return
      root.loading = false
      if (ok && data) {
        root.kind = data.kind || "none"
        root.lines = Array.isArray(data.lines) ? data.lines : []
        root.plainBody = data.text || ""
        root.sourceText = data.source || ""
      } else {
        root.kind = "none"
        root.lines = []
        root.plainBody = ""
        root.sourceText = ""
      }
    })
  }

  onActiveChanged: if (active) fetchForCurrent()
  Component.onCompleted: if (active) fetchForCurrent()

  onActiveLineChanged: {
    if (activeLine >= 0 && timedList.visible && cursor < 0) {
      timedList.positionViewAtIndex(activeLine, ListView.Center)
    }
  }

  Connections {
    target: root.svc
    function onPlayerChanged() {
      if (root.active) root.fetchForCurrent()
    }
  }

  // Timed synced lyrics
  ListView {
    id: timedList
    visible: root.kind === "timed"
    anchors.fill: parent
    anchors.margins: 8
    clip: true
    spacing: 10
    model: root.lines
    highlightMoveDuration: Style.duration(220)

    delegate: Rectangle {
      required property int index
      required property var modelData
      readonly property bool isCurrent: index === root.activeLine
      readonly property bool isFocused: index === root.cursor
      width: ListView.view.width
      height: lineText.implicitHeight + 10
      radius: 8
      color: isFocused ? SwampTheme.Palette.selected : "transparent"
      border.width: isFocused ? 1 : 0
      border.color: SwampTheme.Palette.accent

      UI.CrispText {
        id: lineText
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 6
        anchors.rightMargin: 6
        anchors.verticalCenter: parent.verticalCenter
        wrapMode: Text.WordWrap
        elide: Text.ElideNone
        text: modelData.text || "♪"
        role: isCurrent ? "hero" : "title"
        font.weight: isCurrent ? Font.Bold : Font.Normal
        color: isCurrent ? SwampTheme.Palette.accent : SwampTheme.Palette.secondary
        opacity: (isCurrent || isFocused) ? 1.0 : (index < root.activeLine ? 0.45 : 0.78)
        Behavior on opacity { NumberAnimation { duration: Style.duration(160) } }
      }

      MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: {
          root.cursor = -1
          if (root.svc && modelData.t >= 0) root.svc.seek(modelData.t / 1000)
        }
      }
    }

    footer: Item {
      width: timedList.width
      height: root.sourceText !== "" ? 32 : 8
      UI.CrispText {
        anchors.verticalCenter: parent.verticalCenter
        text: root.sourceText
        role: "caption"
      }
    }
  }

  // Plain text lyrics fallback
  Flickable {
    id: plainFlick
    visible: root.kind === "plain"
    anchors.fill: parent
    anchors.margins: 8
    clip: true
    contentWidth: width
    contentHeight: plainCol.implicitHeight + 16
    boundsBehavior: Flickable.StopAtBounds

    Column {
      id: plainCol
      width: parent.width
      spacing: 14

      UI.CrispText {
        width: parent.width
        wrapMode: Text.WordWrap
        elide: Text.ElideNone
        text: root.plainBody
        role: "body"
        lineHeight: 1.45
      }

      UI.CrispText {
        visible: root.sourceText !== ""
        width: parent.width
        text: root.sourceText
        role: "caption"
      }
    }
  }

  UI.ProgressRing {
    anchors.centerIn: parent
    loading: true
    visible: root.loading
    width: 28
    height: 28
    color: SwampTheme.Palette.accent
  }

  UI.CrispText {
    anchors.centerIn: parent
    visible: !root.loading && root.kind === "none"
    text: (root.svc && root.svc.hasTrack)
      ? SwampTheme.Strings.t("lyrics.unavailable")
      : SwampTheme.Strings.t("lyrics.playToSee")
    role: "meta"
  }
}
