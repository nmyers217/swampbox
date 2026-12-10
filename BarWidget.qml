import QtQuick
import Quickshell
import Quickshell.Io
import qs.Ui
import qs.Commons
import qs.Commons as Commons
import "lib/Model.js" as Model
import "theme" as SwampTheme
import "ui" as UI

// Swampbox Omarchy bar widget.
// Left-click: toggle Mini-Player · Middle-click: play/pause · Right-click: next track
// Scroll: volume ±5% · Shift+Scroll: seek ±10s · Hover: crisp preview card
BarWidget {
  id: root
  moduleName: "ogremagi.swampbox"

  readonly property var _bar: root.bar
  readonly property var svc: _bar && _bar.shell ? _bar.shell.serviceFor("ogremagi.swampbox") : null

  property var savedSettings: null
  readonly property var effectiveSettings: savedSettings === null ? root.settings : savedSettings

  function displaySetting(name, fallback) {
    const value = effectiveSettings ? effectiveSettings[name] : undefined
    return (value === undefined || value === null) ? fallback : value
  }

  FileView {
    path: Quickshell.env("HOME") + "/.config/omarchy/shell.json"
    watchChanges: true
    printErrors: false
    onFileChanged: reload()
    onLoaded: {
      root.savedSettings = Model.extractPluginSettings(text(), root.moduleName)
    }
  }

  function pushSettings() {
    if (!svc || !_bar) return
    svc.shell = _bar.shell
    if (effectiveSettings && Object.keys(effectiveSettings).length > 0) {
      svc.adoptSettings(effectiveSettings)
    }
  }

  property var _registeredSvc: null
  readonly property var _qsWin: QsWindow.window
  readonly property string screenName: (_qsWin && _qsWin.screen)
    ? String(_qsWin.screen.name)
    : ""

  function syncBarRegistration() {
    if (_registeredSvc === svc) return
    if (_registeredSvc && typeof _registeredSvc.unregisterBarWidget === "function") {
      _registeredSvc.unregisterBarWidget(root)
    }
    _registeredSvc = svc
    if (_registeredSvc && typeof _registeredSvc.registerBarWidget === "function") {
      _registeredSvc.registerBarWidget(root)
    }
  }

  onSvcChanged: { syncBarRegistration(); pushSettings() }
  onEffectiveSettingsChanged: pushSettings()
  onBarChanged: pushSettings()
  Component.onCompleted: { syncBarRegistration(); pushSettings() }

  // Popup state: "none" | "mini" | "library"
  property string openSurface: "none"
  property string requestedTab: "library"
  property string requestedSettingsSection: ""
  property string requestedBrowseId: ""

  function openMini() { openSurface = "mini" }
  function openLibrary(tab, settingsSection, browseId) {
    requestedTab = tab || "library"
    requestedSettingsSection = settingsSection || ""
    requestedBrowseId = browseId || ""
    openSurface = "library"
  }
  function close() { openSurface = "none" }
  function toggle() {
    if (openSurface === "none") openSurface = "mini"
    else openSurface = "none"
  }

  // Bind SwampTheme.Palette.accent to the extracted album colour when enabled
  Binding {
    target: SwampTheme.Palette
    property: "accent"
    value: (root.svc && root.svc.albumColorsEnabled && root.svc.albumColor.valid)
      ? root.svc.albumColor.vivid
      : Commons.Color.accent
  }

  // Observe live position whenever playing & visible on bar
  readonly property bool _watchingPos: visible && !!svc && svc.hasTrack
  on_WatchingPosChanged: {
    if (!svc) return
    svc.positionObservers += _watchingPos ? 1 : -1
  }
  Component.onDestruction: {
    if (_registeredSvc && typeof _registeredSvc.unregisterBarWidget === "function") {
      _registeredSvc.unregisterBarWidget(root)
      _registeredSvc = null
    }
    if (svc && _watchingPos) svc.positionObservers = Math.max(0, svc.positionObservers - 1)
  }

  readonly property bool showWhenIdle: String(displaySetting("showWhenIdle", true)) !== "false"
  readonly property bool textMode: String(displaySetting("barStyle", "cover")) === "text"
  readonly property real maxTextWidth: Math.max(60, Number(displaySetting("barMaxWidth", 160)) || 160)
  readonly property bool hasTrack: !!svc && svc.hasTrack
  readonly property bool playing: !!svc && svc.playing
  readonly property bool loading: !!svc && (svc.engineStarting || svc.buffering)
  readonly property real progress: (svc && svc.duration > 0) ? Math.min(1, svc.livePosition / svc.duration) : 0
  readonly property real coverSize: Math.max(18, Math.min(24, barSize - 6))

  visible: hasTrack || showWhenIdle
  implicitWidth: visible ? Math.max(barSize, pillRow.implicitWidth + 12) : 0
  implicitHeight: barSize

  readonly property color barFg: _bar ? _bar.barForeground : Commons.Color.foreground

  Rectangle {
    anchors.centerIn: parent
    width: parent.width - 2
    height: Math.max(20, root.barSize - 4)
    radius: Math.max(6, Style.cornerRadius)
    color: (barMouse.containsMouse || root.openSurface !== "none")
      ? SwampTheme.Palette.fillHover
      : "transparent"
    Behavior on color { ColorAnimation { duration: Style.duration(110) } }
  }

  function handleWheel(wheel) {
    if (!root.svc) return
    const dir = wheel.angleDelta.y > 0 ? 1 : -1
    if (wheel.modifiers & Qt.ShiftModifier) root.svc.seek(root.svc.livePosition + dir * 10)
    else root.svc.setVolume(Model.volumeAfter(root.svc.volume, dir))
  }

  function bindPopup(item, surface) {
    if (!item) return
    item.anchorItem = root
    item.bar = Qt.binding(function() { return root.bar })
    item.svc = Qt.binding(function() { return root.svc })
    item.owner = root
    item.open = Qt.binding(function() { return root.openSurface === surface })
  }

  // Base click/wheel surface for opening the player, adjusting volume, and seeking.
  MouseArea {
    id: barMouse
    anchors.fill: parent
    hoverEnabled: true
    acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
    cursorShape: Qt.PointingHandCursor
    onContainsMouseChanged: if (!containsMouse) hoverCard.open = false

    onClicked: function(mouse) {
      if (mouse.button === Qt.LeftButton) root.toggle()
      else if (mouse.button === Qt.MiddleButton && root.svc) root.svc.transport("toggle")
      else if (mouse.button === Qt.RightButton && root.svc) root.svc.transport("next")
    }

    onWheel: function(wheel) { root.handleWheel(wheel) }
  }

  Row {
    id: pillRow
    anchors.centerIn: parent
    spacing: 5

    Item {
      width: root.coverSize
      height: root.coverSize
      anchors.verticalCenter: parent.verticalCenter

      UI.RoundedArt {
        anchors.centerIn: parent
        width: root.coverSize - 4
        height: root.coverSize - 4
        circle: true
        source: root.svc ? root.svc.trackThumb : ""
        glyph: "note"
        fill: SwampTheme.Palette.bubble
        foreground: root.barFg
        dim: root.hasTrack && !root.playing
      }

      UI.ProgressRing {
        anchors.fill: parent
        visible: root.hasTrack || root.loading
        loading: root.loading
        progress: root.progress
        thickness: 2
        color: SwampTheme.Palette.accent
        trackColor: SwampTheme.Palette.barTrack
      }
    }

    UI.CrispText {
      visible: root.textMode && root.hasTrack && !root.vertical
      anchors.verticalCenter: parent.verticalCenter
      width: Math.min(implicitWidth, root.maxTextWidth)
      text: root.svc ? root.svc.trackTitle : ""
      role: "caption"
      font.weight: Font.Bold
      color: root.barFg
    }

    // Inline bar transport controls: previous, play/pause, next
    Row {
      visible: root.hasTrack && !root.vertical
      anchors.verticalCenter: parent.verticalCenter
      spacing: 1

      Repeater {
        model: [
          { action: "previous", glyph: "previous", size: 12 },
          { action: root.playing ? "pause" : "play", glyph: root.playing ? "pause" : "play", size: 13 },
          { action: "next", glyph: "next", size: 12 }
        ]
        delegate: Item {
          required property var modelData
          width: 20
          height: 20
          anchors.verticalCenter: parent.verticalCenter

          Rectangle {
            anchors.fill: parent
            radius: 10
            color: ctrlMouse.pressed
              ? SwampTheme.Palette.fillPressed
              : (ctrlMouse.containsMouse ? SwampTheme.Palette.fillHover : "transparent")
            Behavior on color { ColorAnimation { duration: Style.duration(90) } }
          }

          UI.Glyph {
            anchors.centerIn: parent
            name: modelData.glyph
            size: modelData.size
            color: ctrlMouse.containsMouse ? SwampTheme.Palette.accent : root.barFg
          }

          MouseArea {
            id: ctrlMouse
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: function(mouse) {
              mouse.accepted = true
              if (root.svc) root.svc.transport(modelData.action)
            }
            onWheel: function(wheel) { root.handleWheel(wheel) }
          }
        }
      }
    }
  }

  // Hover preview card (shown only when no popup is open)
  Timer {
    id: hoverDelay
    interval: 420
    running: barMouse.containsMouse && root.openSurface === "none" && root.hasTrack
    onTriggered: hoverCard.open = true
  }

  PopupCard {
    id: hoverCard
    anchorItem: root
    bar: root.bar
    owner: root
    triggerMode: "hover"
    open: false
    contentWidth: hoverCard.fittedContentWidth(Style.space(264))
    contentHeight: hoverCard.fittedContentHeight(hoverCol.implicitHeight)

    Column {
      id: hoverCol
      width: parent.width
      spacing: Style.space(8)

      Row {
        width: parent.width
        spacing: Style.space(10)

        UI.RoundedArt {
          width: 44
          height: 44
          source: root.svc ? root.svc.trackThumb : ""
        }

        Column {
          width: Math.max(80, parent.width - 54)
          anchors.verticalCenter: parent.verticalCenter
          spacing: 2

          UI.CrispText {
            width: parent.width
            text: root.svc ? root.svc.trackTitle : ""
            role: "title"
          }
          UI.CrispText {
            width: parent.width
            text: root.svc ? root.svc.trackArtist : ""
            role: "meta"
          }
          UI.CrispText {
            width: parent.width
            visible: text !== ""
            text: (root.svc && root.svc.player && root.svc.player.album) ? root.svc.player.album.name : ""
            role: "caption"
          }
        }
      }

      Rectangle {
        width: parent.width
        height: 3
        radius: 1.5
        color: SwampTheme.Palette.barTrack
        Rectangle {
          width: parent.width * root.progress
          height: parent.height
          radius: parent.radius
          color: SwampTheme.Palette.accent
        }
      }
    }
  }

  // Keep popups warm briefly for instant re-open, then unload their fullscreen
  // Wayland PanelWindows and MultiEffect FBOs so quickshell stays lean while idle.
  property bool _miniWarm: false
  property bool _libraryWarm: false

  onOpenSurfaceChanged: {
    if (openSurface !== "none") {
      hoverCard.open = false
      if (root.svc) root.svc.wakeIfStopped()
    }
    if (openSurface === "mini") {
      miniUnloadTimer.stop()
      _miniWarm = true
    } else if (_miniWarm) {
      miniUnloadTimer.restart()
    }
    if (openSurface === "library") {
      libraryUnloadTimer.stop()
      _libraryWarm = true
    } else if (_libraryWarm) {
      libraryUnloadTimer.restart()
    }
  }

  Timer {
    id: miniUnloadTimer
    interval: 180000
    onTriggered: if (root.openSurface !== "mini") root._miniWarm = false
  }

  Timer {
    id: libraryUnloadTimer
    interval: 180000
    onTriggered: if (root.openSurface !== "library") root._libraryWarm = false
  }

  Loader {
    id: miniLoader
    active: root.openSurface === "mini" || root._miniWarm
    source: Qt.resolvedUrl("player/MiniPlayer.qml")
    readonly property var view: item
    onLoaded: {
      root.bindPopup(view, "mini")
      if (view) {
        view.openLibraryRequested.connect(function(tab, sub, browseId) { root.openLibrary(tab, sub || "", browseId || "") })
      }
    }
  }

  Loader {
    id: libraryLoader
    active: root.openSurface === "library" || root._libraryWarm
    source: Qt.resolvedUrl("panel/LibraryPanel.qml")
    readonly property var view: item
    onLoaded: {
      if (view) {
        view.initialTab = Qt.binding(function() { return root.requestedTab })
        view.initialSettingsSection = Qt.binding(function() { return root.requestedSettingsSection })
        view.initialBrowseId = Qt.binding(function() { return root.requestedBrowseId })
        view.backToMiniRequested.connect(function() { root.openMini() })
      }
      root.bindPopup(view, "library")
    }
  }
}
