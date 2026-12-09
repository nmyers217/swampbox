import QtQuick
import qs.Commons
import qs.Commons as Commons
import "../lib/Model.js" as Model
import "../theme" as SwampTheme

// Fuzzy-search Command Palette overlay (Ctrl+K or :) shared by Mini-Player and Library Panel.
// Jumps straight to tabs, playlists, EQ presets, PipeWire outputs, sleep timer, visualizer modes,
// and playback/settings actions from anywhere in the UI.
Rectangle {
  id: root

  property var svc: null
  property string surface: "library"   // "mini" | "library"
  property string activeDrawer: ""
  readonly property bool skipHints: true
  property bool opened: false
  property int selectedIndex: 0
  property real _lastMouseX: -1
  property real _lastMouseY: -1

  signal openLibraryRequested(string tab, string subSection)
  signal openDetailRequested(string browseId)
  signal openMiniRequested()
  signal toggleDrawerRequested(string drawer)
  signal feedback(string message)
  signal closed()

  visible: opened
  color: Qt.rgba(0, 0, 0, 0.50)
  radius: 16
  z: 40

  function openPalette() {
    queryInput.text = ""
    selectedIndex = 0
    _lastMouseX = -1
    _lastMouseY = -1
    opened = true
    if (svc) svc.ensurePlaylists(false)
    Qt.callLater(function() {
      queryInput.forceActiveFocus()
      resultsList.positionViewAtBeginning()
    })
  }

  function closePalette() {
    if (!opened) return
    opened = false
    queryInput.text = ""
    selectedIndex = 0
    closed()
  }

  function settingBool(key, fallback) {
    return svc ? String(svc.setting(key, fallback)) === "true" : fallback
  }

  function settingStr(key, fallback) {
    return svc ? String(svc.setting(key, fallback)) : fallback
  }

  // Recomputed only while opened so closed popups keep zero overhead.
  readonly property var allCommands: {
    if (!opened) return []
    const cmds = []
    const s = root.svc
    const stOn = SwampTheme.Strings.t("palette.state.on"), stOff = SwampTheme.Strings.t("palette.state.off"), stAct = SwampTheme.Strings.t("palette.state.active")

    const add = function(cat, title, glyph, kw, run, sub, active) {
      cmds.push({
        category: cat, title: title, subtitle: sub || "",
        glyph: glyph, keywords: kw, active: !!active, run: run
      })
    }
    const toast = function(msg) { root.feedback(msg) }
    const addToggle = function(cat, key, def, title, glyph, kw) {
      const on = root.settingBool(key, def)
      add(cat, title, glyph, kw, function() {
        const nextVal = !root.settingBool(key, def)
        s.saveSetting(key, nextVal)
        toast(title + " · " + (nextVal ? stOn : stOff))
      }, on ? stOn : stOff, on)
    }
    const addChoices = function(cat, key, def, titleTpl, kwPrefix, items, glyphFn, activeFn) {
      const cur = root.settingStr(key, def)
      for (let i = 0; i < items.length; i++) {
        const it = items[i], val = it[0], lbl = it[1], act = cur === val
        const t = titleTpl.arg(lbl)
        add(cat, t, act ? "check" : glyphFn(it), kwPrefix + " " + val + " " + lbl,
          function() { s.saveSetting(key, val); toast(t) },
          act ? stAct : "", activeFn ? activeFn(val, act) : act)
      }
    }

    const catNav = SwampTheme.Strings.t("palette.cat.navigation")
    const catPlay = SwampTheme.Strings.t("palette.cat.playback")
    const catPlaylist = SwampTheme.Strings.t("palette.cat.playlist")
    const catEq = SwampTheme.Strings.t("palette.cat.equalizer")
    const catOutput = SwampTheme.Strings.t("palette.cat.output")
    const catSleep = SwampTheme.Strings.t("palette.cat.sleep")
    const catVis = SwampTheme.Strings.t("palette.cat.visualizer")
    const catApp = SwampTheme.Strings.t("palette.cat.appearance")
    const catOffline = SwampTheme.Strings.t("palette.cat.offline")
    const catSettings = SwampTheme.Strings.t("palette.cat.settings")

    // ---- Playback ----
    if (s && s.engineReady) {
      const qItems = (s.queue && Array.isArray(s.queue.items)) ? s.queue.items : []
      const qIdx = Math.max(0, Number(s.queue ? s.queue.index : 0) || 0)
      const upcomingCount = Math.max(0, qItems.length - qIdx - 1)

      if (s.hasTrack || qItems.length > 0) {
        const lbl = s.playing ? SwampTheme.Strings.t("transport.pause") : SwampTheme.Strings.t("transport.play")
        add(catPlay, lbl, s.playing ? "pause" : "play", "play pause toggle space playback",
            function() { s.transport("toggle"); toast(lbl) }, s.hasTrack ? s.trackTitle : "", s.playing)
      }
      if (s.hasTrack) {
        const nextLbl = SwampTheme.Strings.t("transport.next")
        const prevLbl = SwampTheme.Strings.t("transport.previous")
        add(catPlay, nextLbl, "next", "next skip forward track song", function() { s.transport("next"); toast(nextLbl) })
        add(catPlay, prevLbl, "previous", "previous prev back track song", function() { s.transport("previous"); toast(prevLbl) })
      }
      if (qItems.length > 2 && upcomingCount >= 2) {
        const upSub = SwampTheme.Strings.tn("palette.upcomingCount", upcomingCount).arg(Commons.I18n.formatNumber(upcomingCount))
        add(catPlay, SwampTheme.Strings.t("palette.cmd.shuffleQueue"), "shuffle", "shuffle random mix queue upcoming",
            function() { s.toggleShuffle(); toast(SwampTheme.Strings.t("palette.toast.shuffled")) }, upSub, s.shuffled)
      }
      add(catPlay, SwampTheme.Strings.t("palette.cmd.cycleRepeat"), s.repeatMode === "ONE" ? "repeat-one" : "repeat",
          "repeat loop all one off", function() {
            const nextMode = Model.nextRepeat(s.repeatMode)
            s.cycleRepeat()
            toast(Model.repeatLabel(nextMode))
          }, Model.repeatLabel(s.repeatMode), s.repeatMode !== "NONE")
      if (s.hasTrack && s.signedIn) {
        const liked = s.likeStatus === "LIKE"
        const likeLbl = liked ? SwampTheme.Strings.t("transport.removeLike") : SwampTheme.Strings.t("transport.like")
        const dislikeLbl = SwampTheme.Strings.t("transport.dislike")
        add(catPlay, likeLbl, liked ? "heart-fill" : "heart", "like heart favorite love",
            function() { s.toggleLike(); toast(likeLbl) }, s.trackTitle, liked)
        add(catPlay, dislikeLbl, "thumb-down", "dislike thumb down",
            function() { s.dislikeCurrent(); toast(dislikeLbl) }, s.trackTitle, s.likeStatus === "DISLIKE")
      }
      if (s.hasTrack) {
        add(catPlay, SwampTheme.Strings.t("palette.cmd.startRadio"), "radio", "radio mix similar station",
            function() { if (s.player && s.player.videoId) { s.startRadio({ videoId: s.player.videoId }); toast(SwampTheme.Strings.t("palette.toast.startingRadio")) } }, s.trackTitle)
        if (s.duration > 0) {
          const seekBy = function(d) {
            return function() { const t = Model.clamp(s.livePosition + d, 0, s.duration); s.seek(t); toast(Model.fmtTime(t)) }
          }
          add(catPlay, SwampTheme.Strings.t("palette.cmd.seekForward"), "forward", "seek forward skip ahead 10s", seekBy(10))
          add(catPlay, SwampTheme.Strings.t("palette.cmd.seekBack"), "back", "seek back rewind 10s", seekBy(-10))
        }
      }
      const volStr = String(s.volume) + "%"
      const muteLbl = s.muted ? SwampTheme.Strings.t("transport.unmute") : SwampTheme.Strings.t("transport.mute")
      add(catPlay, muteLbl, s.muted ? "volume-mute" : "volume-high", "mute unmute silence volume audio",
          function() { s.setMuted(!s.muted); toast(muteLbl) }, volStr, s.muted)
      const volBy = function(d) {
        return function() {
          if (d > 0 && s.muted) s.setMuted(false)
          const nextVol = Model.volumeAfter(s.volume, d)
          s.setVolume(nextVol)
          toast(SwampTheme.Strings.t("palette.toast.volume").arg(nextVol))
        }
      }
      add(catPlay, SwampTheme.Strings.t("palette.cmd.volumeUp"), "volume-high", "volume up louder audio", volBy(2), volStr)
      add(catPlay, SwampTheme.Strings.t("palette.cmd.volumeDown"), "volume-low", "volume down quieter audio", volBy(-2), volStr)
    }

    // ---- Navigation / Tabs ----
    const navTabs = [
      [SwampTheme.Strings.t("palette.cmd.search"), "search", "search find query home", "search", "/"],
      [SwampTheme.Strings.t("nav.home"), "search", "home tab discover", "home", ""],
      [SwampTheme.Strings.t("nav.library"), "list", "library tab playlists songs albums artists", "library", ""],
      [SwampTheme.Strings.t("nav.queue"), "queue", "queue up next tracks", "queue", ""],
      [SwampTheme.Strings.t("nav.lyrics"), "lyrics", "lyrics synced words", "lyrics", ""],
      [SwampTheme.Strings.t("nav.history"), "sleep", "history recent played", "history", ""],
      [SwampTheme.Strings.t("nav.settings"), "gear", "settings preferences config", "settings", ""]
    ]
    for (let ni = 0; ni < navTabs.length; ni++) {
      const nt = navTabs[ni]
      add(catNav, nt[0], nt[1], nt[2], function() { root.openLibraryRequested(nt[3], "") }, nt[4])
    }
    const settingSections = [
      ["account", SwampTheme.Strings.t("settings.section.account"), "artist"],
      ["appearance", SwampTheme.Strings.t("settings.section.appearance"), "grid"],
      ["sound", SwampTheme.Strings.t("settings.section.sound"), "volume-high"],
      ["engine", SwampTheme.Strings.t("settings.section.engine"), "gear"]
    ]
    for (let si = 0; si < settingSections.length; si++) {
      const sec = settingSections[si]
      add(catNav, SwampTheme.Strings.t("palette.cmd.settingsSection").arg(sec[1]), sec[2],
          "settings " + sec[0] + " " + sec[1], function() { root.openLibraryRequested("settings", sec[0]) })
    }
    if (root.surface === "library") {
      add(catNav, SwampTheme.Strings.t("nav.backToMini"), "shrink", "mini player compact back", function() { root.openMiniRequested() })
    } else {
      const drawers = [
        ["queue", SwampTheme.Strings.t("player.quickQueue"), "queue", "drawer quick queue mini"],
        ["eq", SwampTheme.Strings.t("player.equalizer"), "more", "drawer eq equalizer bands"],
        ["sleep", SwampTheme.Strings.t("player.sleepTimer"), "sleep", "drawer sleep timer"],
        ["output", SwampTheme.Strings.t("player.pipewireOutput"), "output", "drawer pipewire output audio sink"]
      ]
      for (let di = 0; di < drawers.length; di++) {
        const d = drawers[di], act = root.activeDrawer === d[0]
        add(catNav, d[1], act ? "check" : d[2], d[3], function() { root.toggleDrawerRequested(d[0]) }, act ? stAct : "", act)
      }
    }

    // ---- Playlists ----
    const playlists = (s && Array.isArray(s.cachedPlaylists)) ? s.cachedPlaylists : []
    for (let pi = 0; pi < playlists.length; pi++) {
      const pl = playlists[pi]
      add(catPlaylist, pl.title, "list", "playlist pl library " + pl.title,
          function() { root.openDetailRequested(pl.browseId) }, pl.subtitle || "")
    }

    // ---- Equalizer ----
    if (s) {
      const eqOn = root.settingBool("eqEnabled", false)
      const eqCur = root.settingStr("eqPreset", "flat")
      const eqKeys = ["flat", "bass", "treble", "vocal", "loudness"]
      for (let ei = 0; ei < eqKeys.length; ei++) {
        const key = eqKeys[ei], preset = Model.EQ_PRESETS[key], act = eqOn && eqCur === key
        const t = SwampTheme.Strings.t("palette.cmd.eqPreset").arg(preset.label)
        add(catEq, t, act ? "check" : "more", "eq equalizer preset " + key + " " + preset.label,
            function() { s.applyEqPreset(key); toast(t) }, act ? stAct : "", act)
      }
      addToggle(catEq, "eqEnabled", false, SwampTheme.Strings.t("settings.sound.eqEnabled"), "more", "eq equalizer toggle enable disable")
      addToggle(catEq, "eqLoudness", false, SwampTheme.Strings.t("settings.sound.eqLoudness"), "more", "eq loudness compressor dynamics")
    }

    // ---- PipeWire Outputs ----
    const sinks = (s && Array.isArray(s.audioSinks)) ? s.audioSinks : []
    for (let oi = 0; oi < sinks.length; oi++) {
      const sk = sinks[oi]
      const chosen = !!s && ((s.selectedSink && s.selectedSink === sk.name) || (!s.selectedSink && sk.isDefault))
      const t = sk.isDefault ? SwampTheme.Strings.t("drawer.defaultSink").arg(sk.label) : sk.label
      add(catOutput, t, chosen ? "check" : "output", "output audio sink pipewire device speaker headphones " + sk.label + " " + sk.name,
          function() { s.moveAudioToSink(sk.name); toast(SwampTheme.Strings.t("palette.toast.output").arg(t)) }, chosen ? stAct : "", chosen)
    }

    // ---- Sleep Timer ----
    if (s) {
      for (let ti = 0; ti < Model.SLEEP_OPTIONS.length; ti++) {
        const opt = Model.SLEEP_OPTIONS[ti]
        if (opt.minutes < 0 && !s.hasTrack) continue
        const label = opt.minutes === 0 ? SwampTheme.Strings.t("drawer.sleepOff") : (opt.minutes < 0 ? SwampTheme.Strings.t("drawer.sleepAfterTrack") : opt.label)
        const isCur = (opt.minutes === 0 && !s.sleepEndOfTrack && s.sleepMinutes === 0)
          || (opt.minutes < 0 && s.sleepEndOfTrack)
          || (opt.minutes > 0 && s.sleepMinutes === opt.minutes)
        const t = SwampTheme.Strings.t("palette.cmd.sleepTimer").arg(label)
        add(catSleep, t, isCur ? "check" : "sleep", "sleep timer stop pause " + label + " " + opt.minutes,
            function() { s.setSleepTimer(opt.minutes); toast(t) }, isCur ? stAct : "", isCur && opt.minutes !== 0)
      }
    }

    // ---- Visualizer, Appearance, Sound, Engine & Offline ----
    if (s) {
      addChoices(catVis, "visualizer", "spectrum", SwampTheme.Strings.t("palette.cmd.visualizerMode"), "visualizer vis spectrum waveform radial halo audio", [
        ["spectrum", SwampTheme.Strings.t("settings.appearance.visualizerSpectrum")],
        ["waveform", SwampTheme.Strings.t("settings.appearance.visualizerWaveform")],
        ["radial", SwampTheme.Strings.t("settings.appearance.visualizerRadial")],
        ["off", SwampTheme.Strings.t("settings.appearance.visualizerOff")]
      ], function() { return "radio" })

      const curArt = root.settingStr("artwork", "dial")
      const artModes = [
        ["dial", SwampTheme.Strings.t("settings.appearance.cdWheel"), "album"],
        ["flow", SwampTheme.Strings.t("settings.appearance.coverFlow"), "grid"],
        ["visualizer", SwampTheme.Strings.t("settings.appearance.visualizerShowcase"), "radio"]
      ]
      for (let ai = 0; ai < artModes.length; ai++) {
        const am = artModes[ai], act = curArt === am[0]
        const t = SwampTheme.Strings.t("palette.cmd.artworkStyle").arg(am[1])
        add(catApp, t, act ? "check" : am[2], "artwork showcase style cd wheel cover flow visualizer " + am[0] + " " + am[1],
          function() {
            const patch = { artwork: am[0] }
            if (am[0] === "visualizer" && root.settingStr("visualizer", "spectrum") === "off") patch.visualizer = "spectrum"
            if (root.surface === "mini" && root.settingStr("playerSize", "full") !== "full") patch.playerSize = "full"
            s.writeSettings(patch)
            toast(t)
          }, act ? stAct : "", act)
      }

      addChoices(catApp, "playerSize", "full", SwampTheme.Strings.t("palette.cmd.playerSize"), "size player mini full compact small", [
        ["full", SwampTheme.Strings.t("settings.appearance.sizeFull")],
        ["compact", SwampTheme.Strings.t("settings.appearance.sizeCompact")],
        ["small", SwampTheme.Strings.t("settings.appearance.sizeSmall")]
      ], function(it) { return it[0] === "full" ? "expand" : "shrink" })

      addToggle(catApp, "albumColors", true, SwampTheme.Strings.t("settings.appearance.albumColors"), "design", "album colors bloom accent theme")
      addToggle(catApp, "desktopBlur", true, SwampTheme.Strings.t("settings.appearance.desktopBlur"), "design", "blur frosted glass hyprland")
      const calmOn = root.settingStr("motion", "full") === "reduced"
      const calmLbl = SwampTheme.Strings.t("settings.appearance.motionCalm")
      add(catApp, calmLbl, "design", "motion reduced calm animations",
          function() { s.saveSetting("motion", calmOn ? "full" : "reduced"); toast(calmLbl) }, calmOn ? stOn : stOff, calmOn)

      addToggle(catSettings, "normalizeLoudness", true, SwampTheme.Strings.t("settings.sound.normalizeLoudness"), "volume-high", "normalize loudness lufs gain volume")
      addToggle(catSettings, "trimSilence", false, SwampTheme.Strings.t("settings.sound.trimSilence"), "volume-low", "trim silence gapless intro outro")
      addChoices(catSettings, "crossfadeSecs", "0", SwampTheme.Strings.t("palette.cmd.crossfade"), "crossfade fade blend transition", [
        ["0", SwampTheme.Strings.t("settings.sound.crossfadeOff")],
        ["2", "2s"], ["4", "4s"], ["6", "6s"], ["8", "8s"], ["12", "12s"]
      ], function() { return "shuffle" }, function(val, act) { return act && val !== "0" })
      addToggle(catSettings, "notify", true, SwampTheme.Strings.t("settings.sound.notify"), "note", "notify notifications desktop popup")
      addToggle(catSettings, "globalKeys", true, SwampTheme.Strings.t("settings.engine.globalKeys"), "gear", "global hotkeys shortcuts hyprland")

      const isStopped = s.engine && s.engine.status === "stopped"
      const engLbl = isStopped ? SwampTheme.Strings.t("settings.engine.start") : SwampTheme.Strings.t("settings.engine.stop")
      add(catSettings, engLbl, "gear", "engine daemon start stop", function() { if (isStopped) s.startEngine(); else s.stopEngine(); toast(engLbl) })
      const rstLbl = SwampTheme.Strings.t("settings.engine.restart")
      add(catSettings, rstLbl, "gear", "engine daemon restart reload", function() { s.restartEngine(); toast(rstLbl) })
      add(catSettings, SwampTheme.Strings.t("settings.engine.clearArtCache"), "gear", "clear artwork cache images disk", function() {
        s.clearArtCache(function(ok, data) {
          const n = data ? (data.removed || 0) : 0
          toast(ok ? SwampTheme.Strings.tn("settings.engine.clearedImages", n).arg(n) : SwampTheme.Strings.t("settings.engine.clearCacheFailed"))
        })
      })

      const offSub = s.offlineTrackCount > 0 ? SwampTheme.Strings.t("offline.summary").arg(s.offlineTrackCount).arg(Model.formatBytes(s.offlineTotalBytes)) : ""
      add(catOffline, SwampTheme.Strings.t("palette.cmd.openOffline"), "download", "offline cache downloaded local pinned library",
          function() { root.openLibraryRequested("library", "offline") }, offSub)
      if (s.offlineTrackCount > 0) {
        add(catOffline, SwampTheme.Strings.t("palette.cmd.playOffline"), "play", "play offline local cached tracks",
            function() { s.playOffline("", "", false); toast(SwampTheme.Strings.t("palette.toast.playingOffline")) }, offSub)
        add(catOffline, SwampTheme.Strings.t("palette.cmd.shuffleOffline"), "shuffle", "shuffle offline local cached tracks",
            function() { s.playOffline("", "", true); toast(SwampTheme.Strings.t("palette.toast.playingOffline")) }, offSub)
      }
      if (s.hasTrack && s.player && s.player.videoId) {
        const curOff = s.isTrackOffline(s.player.videoId)
        add(catOffline, curOff ? SwampTheme.Strings.t("palette.cmd.unpinCurrentOffline") : SwampTheme.Strings.t("palette.cmd.pinCurrentOffline"),
            curOff ? "check" : "download", "pin unpin save download offline current track song",
            function() {
              if (curOff) { s.unpinTrack(s.player.videoId); toast(SwampTheme.Strings.t("palette.toast.unpinnedOffline")) }
              else { s.pinTrack(s.player.videoId); toast(SwampTheme.Strings.t("palette.toast.pinnedOffline")) }
            }, s.trackTitle, curOff)
      }
      if (s.signedIn) {
        const likedOff = s.isCollectionPinned("liked")
        add(catOffline, SwampTheme.Strings.t("palette.cmd.pinLikedOffline"), likedOff ? "check" : "download",
            "pin download liked songs offline cache",
            function() {
              s.pinCollection({ collectionId: "liked", kind: "liked", title: SwampTheme.Strings.t("library.tab.songs"), playlistId: "LM" })
              toast(SwampTheme.Strings.t("palette.toast.pinnedOffline"))
            }, likedOff ? stAct : "", likedOff)
      }
    }

    return cmds
  }

  readonly property var filteredCommands: Model.filterCommands(allCommands, queryInput.text)

  onFilteredCommandsChanged: {
    if (selectedIndex >= filteredCommands.length) {
      selectedIndex = filteredCommands.length > 0 ? 0 : -1
    } else if (selectedIndex < 0 && filteredCommands.length > 0) {
      selectedIndex = 0
    }
  }

  function moveSelection(delta) {
    const n = filteredCommands.length
    if (n <= 0) return
    const cur = selectedIndex < 0 ? 0 : selectedIndex
    selectedIndex = (cur + delta % n + n) % n
    resultsList.positionViewAtIndex(selectedIndex, ListView.Contain)
  }

  function executeCommand(cmd) {
    if (!cmd || typeof cmd.run !== "function") return
    closePalette()
    cmd.run()
  }

  function executeSelected() {
    if (selectedIndex >= 0 && selectedIndex < filteredCommands.length) {
      executeCommand(filteredCommands[selectedIndex])
    }
  }

  // Click scrim outside card to dismiss
  MouseArea {
    anchors.fill: parent
    onClicked: root.closePalette()
  }

  Rectangle {
    id: card
    anchors.horizontalCenter: parent.horizontalCenter
    y: Math.min(34, Math.max(12, Math.round((parent.height - height) * 0.22)))
    width: Math.min(parent.width - 24, 460)
    height: Math.min(parent.height - 24, 386)
    radius: 14
    color: SwampTheme.Palette.card
    border.width: 1
    border.color: SwampTheme.Palette.outline

    // Absorb clicks inside the card
    MouseArea { anchors.fill: parent }

    Column {
      anchors.fill: parent
      anchors.margins: 10
      spacing: 8

      // ---- Search input row ----
      Rectangle {
        width: parent.width
        height: 36
        radius: 10
        color: SwampTheme.Palette.fill
        border.width: 1
        border.color: queryInput.activeFocus ? SwampTheme.Palette.accent : SwampTheme.Palette.hairline

        Row {
          anchors.fill: parent
          anchors.leftMargin: 10
          anchors.rightMargin: 8
          spacing: 8

          Glyph {
            anchors.verticalCenter: parent.verticalCenter
            name: "search"
            size: 14
            color: SwampTheme.Palette.accent
          }

          Item {
            width: Math.max(80, parent.width - 14 - (clearBtn.visible ? clearBtn.implicitWidth + 16 : 8))
            height: parent.height

            TextInput {
              id: queryInput
              activeFocusOnTab: root.opened
              anchors.fill: parent
              verticalAlignment: TextInput.AlignVCenter
              color: SwampTheme.Palette.text
              selectionColor: SwampTheme.Palette.accent
              selectedTextColor: SwampTheme.Palette.accentText
              font.family: Style.fontFamily
              font.pixelSize: Math.max(12, Style.font.body)
              renderType: Text.NativeRendering
              font.hintingPreference: Font.PreferVerticalHinting
              selectByMouse: true
              clip: true

              onTextChanged: {
                root.selectedIndex = 0
                resultsList.positionViewAtBeginning()
              }

              Keys.onPressed: function(event) {
                const k = event.key
                const ctrl = !!(event.modifiers & Qt.ControlModifier)
                if (k === Qt.Key_Escape || (ctrl && k === Qt.Key_K)) {
                  root.closePalette()
                  event.accepted = true
                } else if (k === Qt.Key_Down || (ctrl && (k === Qt.Key_N || k === Qt.Key_J))) {
                  root.moveSelection(1)
                  event.accepted = true
                } else if (k === Qt.Key_Up || (ctrl && k === Qt.Key_P)) {
                  root.moveSelection(-1)
                  event.accepted = true
                } else if (k === Qt.Key_PageDown) {
                  root.moveSelection(6)
                  event.accepted = true
                } else if (k === Qt.Key_PageUp) {
                  root.moveSelection(-6)
                  event.accepted = true
                } else if (ctrl && k === Qt.Key_U) {
                  queryInput.text = ""
                  event.accepted = true
                } else if (k === Qt.Key_Return || k === Qt.Key_Enter) {
                  root.executeSelected()
                  event.accepted = true
                }
              }

              CrispText {
                anchors.fill: parent
                verticalAlignment: Text.AlignVCenter
                visible: queryInput.text === ""
                text: SwampTheme.Strings.t("palette.placeholder")
                role: "caption"
              }
            }
          }

          HitButton {
            id: clearBtn
            activeFocusOnTab: false
            visible: queryInput.text !== ""
            anchors.verticalCenter: parent.verticalCenter
            glyph: "close"
            glyphSize: 12
            circular: true
            onClicked: {
              queryInput.text = ""
              queryInput.forceActiveFocus()
            }
          }
        }
      }

      // ---- Filtered command results ----
      Item {
        width: parent.width
        height: Math.max(40, parent.height - 70)

        ListView {
          id: resultsList
          anchors.fill: parent
          clip: true
          spacing: 2
          boundsBehavior: Flickable.StopAtBounds
          model: root.filteredCommands

          delegate: Rectangle {
            id: cmdRow
            required property var modelData
            required property int index
            readonly property bool isSelected: index === root.selectedIndex

            width: ListView.view.width
            height: 36
            radius: 8
            color: isSelected
              ? SwampTheme.Palette.selected
              : (rowMouse.containsMouse ? SwampTheme.Palette.fillHover : "transparent")
            border.width: isSelected ? 1 : 0
            border.color: SwampTheme.Palette.accent

            Row {
              anchors.fill: parent
              anchors.leftMargin: 10
              anchors.rightMargin: 10
              spacing: 8

              Glyph {
                anchors.verticalCenter: parent.verticalCenter
                name: cmdRow.modelData.glyph || "note"
                size: 14
                color: (cmdRow.modelData.active || cmdRow.isSelected)
                  ? SwampTheme.Palette.accent
                  : SwampTheme.Palette.secondary
              }

              Column {
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(60, parent.width - 14 - catBadge.width - 16)
                spacing: 0

                CrispText {
                  width: parent.width
                  text: cmdRow.modelData.title || ""
                  role: "body"
                  font.weight: cmdRow.isSelected ? Font.Bold : Font.Normal
                }
                CrispText {
                  width: parent.width
                  visible: text !== ""
                  text: cmdRow.modelData.subtitle || ""
                  role: "caption"
                  color: cmdRow.modelData.active ? SwampTheme.Palette.accent : SwampTheme.Palette.tertiary
                }
              }

              Rectangle {
                id: catBadge
                anchors.verticalCenter: parent.verticalCenter
                width: catLabel.implicitWidth + 10
                height: 20
                radius: 6
                color: SwampTheme.Palette.fill

                CrispText {
                  id: catLabel
                  anchors.centerIn: parent
                  text: cmdRow.modelData.category || ""
                  role: "caption"
                }
              }
            }

            MouseArea {
              id: rowMouse
              anchors.fill: parent
              hoverEnabled: true
              cursorShape: Qt.PointingHandCursor
              onPositionChanged: function(mouse) {
                const pt = mapToItem(root, mouse.x, mouse.y)
                if (root._lastMouseX >= 0 && (Math.abs(pt.x - root._lastMouseX) > 1 || Math.abs(pt.y - root._lastMouseY) > 1)) {
                  root.selectedIndex = cmdRow.index
                }
                root._lastMouseX = pt.x
                root._lastMouseY = pt.y
              }
              onClicked: root.executeCommand(cmdRow.modelData)
            }
          }
        }

        CrispText {
          visible: root.filteredCommands.length === 0
          anchors.centerIn: parent
          width: parent.width - 24
          horizontalAlignment: Text.AlignHCenter
          text: SwampTheme.Strings.t("palette.noMatches").arg(queryInput.text)
          role: "meta"
        }
      }

      // ---- Footer keyboard hint ----
      Item {
        width: parent.width
        height: 18

        CrispText {
          anchors.left: parent.left
          anchors.verticalCenter: parent.verticalCenter
          text: SwampTheme.Strings.t("palette.footerHint")
          role: "caption"
        }

        CrispText {
          anchors.right: parent.right
          anchors.verticalCenter: parent.verticalCenter
          text: (root.svc && root.svc.playlistsLoading)
            ? SwampTheme.Strings.t("palette.loadingPlaylists")
            : SwampTheme.Strings.tn("palette.count", root.filteredCommands.length).arg(Commons.I18n.formatNumber(root.filteredCommands.length))
          role: "caption"
        }
      }
    }
  }
}
