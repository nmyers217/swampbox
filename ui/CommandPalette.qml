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

    const add = function(id, cat, title, glyph, kw, action, arg, sub, active) {
      cmds.push({
        id: id, category: cat, title: title, subtitle: sub || "",
        glyph: glyph, keywords: kw, active: !!active, action: action,
        arg: arg === undefined ? "" : arg
      })
    }
    const addToggle = function(id, cat, key, def, title, glyph, kw) {
      const on = root.settingBool(key, def)
      add(id, cat, title, glyph, kw, "toggleSetting", { key: key, def: def }, on ? stOn : stOff, on)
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
        add("play-toggle", catPlay, s.playing ? SwampTheme.Strings.t("transport.pause") : SwampTheme.Strings.t("transport.play"),
            s.playing ? "pause" : "play", "play pause toggle space playback",
            "transport", "toggle", s.hasTrack ? s.trackTitle : "", s.playing)
      }
      if (s.hasTrack) {
        add("play-next", catPlay, SwampTheme.Strings.t("transport.next"), "next", "next skip forward track song", "transport", "next")
        add("play-prev", catPlay, SwampTheme.Strings.t("transport.previous"), "previous", "previous prev back track song", "transport", "previous")
      }
      if (qItems.length > 2 && upcomingCount >= 2) {
        const upSub = SwampTheme.Strings.tn("palette.upcomingCount", upcomingCount).arg(Commons.I18n.formatNumber(upcomingCount))
        add("play-shuffle", catPlay, SwampTheme.Strings.t("palette.cmd.shuffleQueue"), "shuffle", "shuffle random mix queue upcoming", "shuffle", "", upSub, s.shuffled)
      }
      add("play-repeat", catPlay, SwampTheme.Strings.t("palette.cmd.cycleRepeat"), s.repeatMode === "ONE" ? "repeat-one" : "repeat",
          "repeat loop all one off", "repeat", "", Model.repeatLabel(s.repeatMode), s.repeatMode !== "NONE")
      if (s.hasTrack && s.signedIn) {
        const liked = s.likeStatus === "LIKE"
        add("play-like", catPlay, liked ? SwampTheme.Strings.t("transport.removeLike") : SwampTheme.Strings.t("transport.like"),
            liked ? "heart-fill" : "heart", "like heart favorite love", "like", "", s.trackTitle, liked)
        add("play-dislike", catPlay, SwampTheme.Strings.t("transport.dislike"), "thumb-down", "dislike thumb down",
            "dislike", "", s.trackTitle, s.likeStatus === "DISLIKE")
      }
      if (s.hasTrack) {
        add("play-radio", catPlay, SwampTheme.Strings.t("palette.cmd.startRadio"), "radio", "radio mix similar station", "radioCurrent", "", s.trackTitle)
        if (s.duration > 0) {
          add("seek-fwd", catPlay, SwampTheme.Strings.t("palette.cmd.seekForward"), "forward", "seek forward skip ahead 10s", "seekDelta", 10)
          add("seek-back", catPlay, SwampTheme.Strings.t("palette.cmd.seekBack"), "back", "seek back rewind 10s", "seekDelta", -10)
        }
      }
      const volStr = String(s.volume) + "%"
      add("play-mute", catPlay, s.muted ? SwampTheme.Strings.t("transport.unmute") : SwampTheme.Strings.t("transport.mute"),
          s.muted ? "volume-mute" : "volume-high", "mute unmute silence volume audio", "muteToggle", "", volStr, s.muted)
      add("vol-up", catPlay, SwampTheme.Strings.t("palette.cmd.volumeUp"), "volume-high", "volume up louder audio", "volumeDelta", 2, volStr)
      add("vol-down", catPlay, SwampTheme.Strings.t("palette.cmd.volumeDown"), "volume-low", "volume down quieter audio", "volumeDelta", -2, volStr)
    }

    // ---- Navigation / Tabs ----
    const navTabs = [
      ["nav-search", SwampTheme.Strings.t("palette.cmd.search"), "search", "search find query home", "search", "/"],
      ["nav-home", SwampTheme.Strings.t("nav.home"), "search", "home tab discover", "home", ""],
      ["nav-library", SwampTheme.Strings.t("nav.library"), "list", "library tab playlists songs albums artists", "library", ""],
      ["nav-queue", SwampTheme.Strings.t("nav.queue"), "queue", "queue up next tracks", "queue", ""],
      ["nav-lyrics", SwampTheme.Strings.t("nav.lyrics"), "lyrics", "lyrics synced words", "lyrics", ""],
      ["nav-history", SwampTheme.Strings.t("nav.history"), "sleep", "history recent played", "history", ""],
      ["nav-settings", SwampTheme.Strings.t("nav.settings"), "gear", "settings preferences config", "settings", ""]
    ]
    for (let ni = 0; ni < navTabs.length; ni++) {
      const nt = navTabs[ni]
      add(nt[0], catNav, nt[1], nt[2], nt[3], "openTab", { tab: nt[4], sub: "" }, nt[5])
    }
    const settingSections = [
      ["account", SwampTheme.Strings.t("settings.section.account"), "artist"],
      ["appearance", SwampTheme.Strings.t("settings.section.appearance"), "grid"],
      ["sound", SwampTheme.Strings.t("settings.section.sound"), "volume-high"],
      ["engine", SwampTheme.Strings.t("settings.section.engine"), "gear"]
    ]
    for (let si = 0; si < settingSections.length; si++) {
      const sec = settingSections[si]
      add("nav-settings-" + sec[0], catNav, SwampTheme.Strings.t("palette.cmd.settingsSection").arg(sec[1]), sec[2],
          "settings " + sec[0] + " " + sec[1], "openTab", { tab: "settings", sub: sec[0] })
    }
    if (root.surface === "library") {
      add("nav-mini", catNav, SwampTheme.Strings.t("nav.backToMini"), "shrink", "mini player compact back", "openMini", "")
    } else {
      const drawers = [
        ["queue", SwampTheme.Strings.t("player.quickQueue"), "queue", "drawer quick queue mini"],
        ["eq", SwampTheme.Strings.t("player.equalizer"), "more", "drawer eq equalizer bands"],
        ["sleep", SwampTheme.Strings.t("player.sleepTimer"), "sleep", "drawer sleep timer"],
        ["output", SwampTheme.Strings.t("player.pipewireOutput"), "output", "drawer pipewire output audio sink"]
      ]
      for (let di = 0; di < drawers.length; di++) {
        const d = drawers[di]
        const act = root.activeDrawer === d[0]
        add("drawer-" + d[0], catNav, d[1], act ? "check" : d[2], d[3], "drawer", d[0], act ? stAct : "", act)
      }
    }

    // ---- Playlists ----
    const playlists = (s && Array.isArray(s.cachedPlaylists)) ? s.cachedPlaylists : []
    for (let pi = 0; pi < playlists.length; pi++) {
      const pl = playlists[pi]
      add("pl-" + pl.browseId, catPlaylist, pl.title, "list", "playlist pl library " + pl.title, "openDetail", pl.browseId, pl.subtitle || "")
    }

    // ---- Equalizer ----
    if (s) {
      const eqOn = root.settingBool("eqEnabled", false)
      const eqCur = root.settingStr("eqPreset", "flat")
      const eqKeys = ["flat", "bass", "treble", "vocal", "loudness"]
      for (let ei = 0; ei < eqKeys.length; ei++) {
        const key = eqKeys[ei]
        const preset = Model.EQ_PRESETS[key]
        const act = eqOn && eqCur === key
        add("eq-preset-" + key, catEq, SwampTheme.Strings.t("palette.cmd.eqPreset").arg(preset.label), act ? "check" : "more",
            "eq equalizer preset " + key + " " + preset.label, "eqPreset", key, act ? stAct : "", act)
      }
      addToggle("eq-toggle", catEq, "eqEnabled", false, SwampTheme.Strings.t("settings.sound.eqEnabled"), "more", "eq equalizer toggle enable disable")
      addToggle("eq-loudness", catEq, "eqLoudness", false, SwampTheme.Strings.t("settings.sound.eqLoudness"), "more", "eq loudness compressor dynamics")
    }

    // ---- PipeWire Outputs ----
    const sinks = (s && Array.isArray(s.audioSinks)) ? s.audioSinks : []
    for (let oi = 0; oi < sinks.length; oi++) {
      const sk = sinks[oi]
      const chosen = !!s && ((s.selectedSink && s.selectedSink === sk.name) || (!s.selectedSink && sk.isDefault))
      add("sink-" + sk.name, catOutput, sk.isDefault ? SwampTheme.Strings.t("drawer.defaultSink").arg(sk.label) : sk.label,
          chosen ? "check" : "output", "output audio sink pipewire device speaker headphones " + sk.label + " " + sk.name,
          "audioSink", sk.name, chosen ? stAct : "", chosen)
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
        add("sleep-" + opt.minutes, catSleep, SwampTheme.Strings.t("palette.cmd.sleepTimer").arg(label), isCur ? "check" : "sleep",
            "sleep timer stop pause " + label + " " + opt.minutes, "sleepTimer", opt.minutes, isCur ? stAct : "", isCur && opt.minutes !== 0)
      }
    }

    // ---- Visualizer, Appearance, Sound, Engine & Offline ----
    if (s) {
      const curViz = root.settingStr("visualizer", "spectrum")
      const vizModes = [
        ["spectrum", SwampTheme.Strings.t("settings.appearance.visualizerSpectrum")],
        ["waveform", SwampTheme.Strings.t("settings.appearance.visualizerWaveform")],
        ["radial", SwampTheme.Strings.t("settings.appearance.visualizerRadial")],
        ["off", SwampTheme.Strings.t("settings.appearance.visualizerOff")]
      ]
      for (let vi = 0; vi < vizModes.length; vi++) {
        const vm = vizModes[vi], act = curViz === vm[0]
        add("viz-" + vm[0], catVis, SwampTheme.Strings.t("palette.cmd.visualizerMode").arg(vm[1]), act ? "check" : "radio",
            "visualizer vis spectrum waveform radial halo audio " + vm[0] + " " + vm[1],
            "setSetting", { key: "visualizer", value: vm[0] }, act ? stAct : "", act)
      }

      const curArt = root.settingStr("artwork", "dial")
      const artModes = [
        ["dial", SwampTheme.Strings.t("settings.appearance.cdWheel"), "album"],
        ["flow", SwampTheme.Strings.t("settings.appearance.coverFlow"), "grid"],
        ["visualizer", SwampTheme.Strings.t("settings.appearance.visualizerShowcase"), "radio"]
      ]
      for (let ai = 0; ai < artModes.length; ai++) {
        const am = artModes[ai], act = curArt === am[0]
        add("art-" + am[0], catApp, SwampTheme.Strings.t("palette.cmd.artworkStyle").arg(am[1]), act ? "check" : am[2],
            "artwork showcase style cd wheel cover flow visualizer " + am[0] + " " + am[1],
            "setArtwork", am[0], act ? stAct : "", act)
      }

      const curSize = root.settingStr("playerSize", "full")
      const sizes = [
        ["full", SwampTheme.Strings.t("settings.appearance.sizeFull")],
        ["compact", SwampTheme.Strings.t("settings.appearance.sizeCompact")],
        ["small", SwampTheme.Strings.t("settings.appearance.sizeSmall")]
      ]
      for (let szi = 0; szi < sizes.length; szi++) {
        const sz = sizes[szi], act = curSize === sz[0]
        add("size-" + sz[0], catApp, SwampTheme.Strings.t("palette.cmd.playerSize").arg(sz[1]),
            act ? "check" : (sz[0] === "full" ? "expand" : "shrink"),
            "size player mini full compact small " + sz[0], "setSetting", { key: "playerSize", value: sz[0] }, act ? stAct : "", act)
      }

      addToggle("app-bloom", catApp, "albumColors", true, SwampTheme.Strings.t("settings.appearance.albumColors"), "design", "album colors bloom accent theme")
      addToggle("app-blur", catApp, "desktopBlur", true, SwampTheme.Strings.t("settings.appearance.desktopBlur"), "design", "blur frosted glass hyprland")
      const calmOn = root.settingStr("motion", "full") === "reduced"
      add("app-motion", catApp, SwampTheme.Strings.t("settings.appearance.motionCalm"), "design", "motion reduced calm animations",
          "setSetting", { key: "motion", value: calmOn ? "full" : "reduced" }, calmOn ? stOn : stOff, calmOn)

      addToggle("snd-norm", catSettings, "normalizeLoudness", true, SwampTheme.Strings.t("settings.sound.normalizeLoudness"), "volume-high", "normalize loudness lufs gain volume")
      addToggle("snd-trim", catSettings, "trimSilence", false, SwampTheme.Strings.t("settings.sound.trimSilence"), "volume-low", "trim silence gapless intro outro")
      const curXfade = root.settingStr("crossfadeSecs", "0")
      const xfades = [["0", SwampTheme.Strings.t("settings.sound.crossfadeOff")], ["2", "2s"], ["4", "4s"], ["6", "6s"], ["8", "8s"], ["12", "12s"]]
      for (let xi = 0; xi < xfades.length; xi++) {
        const xf = xfades[xi], act = curXfade === xf[0]
        add("xfade-" + xf[0], catSettings, SwampTheme.Strings.t("palette.cmd.crossfade").arg(xf[1]), act ? "check" : "shuffle",
            "crossfade fade blend transition " + xf[1], "setSetting", { key: "crossfadeSecs", value: xf[0] }, act ? stAct : "", act && xf[0] !== "0")
      }
      addToggle("snd-notify", catSettings, "notify", true, SwampTheme.Strings.t("settings.sound.notify"), "note", "notify notifications desktop popup")
      addToggle("eng-keys", catSettings, "globalKeys", true, SwampTheme.Strings.t("settings.engine.globalKeys"), "gear", "global hotkeys shortcuts hyprland")

      const isStopped = s.engine && s.engine.status === "stopped"
      add("eng-start-stop", catSettings, isStopped ? SwampTheme.Strings.t("settings.engine.start") : SwampTheme.Strings.t("settings.engine.stop"), "gear", "engine daemon start stop", isStopped ? "engineStart" : "engineStop")
      add("eng-restart", catSettings, SwampTheme.Strings.t("settings.engine.restart"), "gear", "engine daemon restart reload", "engineRestart")
      add("eng-clear-cache", catSettings, SwampTheme.Strings.t("settings.engine.clearArtCache"), "gear", "clear artwork cache images disk", "clearCache")

      const offSub = s.offlineTrackCount > 0 ? SwampTheme.Strings.t("offline.summary").arg(s.offlineTrackCount).arg(Model.formatBytes(s.offlineTotalBytes)) : ""
      add("offline-open", catOffline, SwampTheme.Strings.t("palette.cmd.openOffline"), "download", "offline cache downloaded local pinned library", "openTab", { tab: "library", sub: "offline" }, offSub)
      if (s.offlineTrackCount > 0) {
        add("offline-play", catOffline, SwampTheme.Strings.t("palette.cmd.playOffline"), "play", "play offline local cached tracks", "playOffline", { shuffle: false }, offSub)
        add("offline-shuffle", catOffline, SwampTheme.Strings.t("palette.cmd.shuffleOffline"), "shuffle", "shuffle offline local cached tracks", "playOffline", { shuffle: true }, offSub)
      }
      if (s.hasTrack && s.player && s.player.videoId) {
        const curOff = s.isTrackOffline(s.player.videoId)
        add("offline-pin-current", catOffline, curOff ? SwampTheme.Strings.t("palette.cmd.unpinCurrentOffline") : SwampTheme.Strings.t("palette.cmd.pinCurrentOffline"),
            curOff ? "check" : "download", "pin unpin save download offline current track song",
            curOff ? "unpinCurrentOffline" : "pinCurrentOffline", "", s.trackTitle, curOff)
      }
      if (s.signedIn) {
        const likedOff = s.isCollectionPinned("liked")
        add("offline-pin-liked", catOffline, SwampTheme.Strings.t("palette.cmd.pinLikedOffline"), likedOff ? "check" : "download",
            "pin download liked songs offline cache", "pinLikedOffline", "", likedOff ? stAct : "", likedOff)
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
    if (!cmd) return
    const act = cmd.action
    const arg = cmd.arg
    const title = cmd.title || ""
    const s = root.svc
    closePalette()

    if (act === "transport" && s) {
      s.transport(arg)
      root.feedback(title)
    } else if (act === "shuffle" && s) {
      s.toggleShuffle()
      root.feedback(SwampTheme.Strings.t("palette.toast.shuffled"))
    } else if (act === "repeat" && s) {
      const nextMode = Model.nextRepeat(s.repeatMode)
      s.cycleRepeat()
      root.feedback(Model.repeatLabel(nextMode))
    } else if (act === "like" && s) {
      s.toggleLike()
      root.feedback(title)
    } else if (act === "dislike" && s) {
      s.dislikeCurrent()
      root.feedback(title)
    } else if (act === "radioCurrent" && s && s.player && s.player.videoId) {
      s.startRadio({ videoId: s.player.videoId })
      root.feedback(SwampTheme.Strings.t("palette.toast.startingRadio"))
    } else if (act === "seekDelta" && s && s.duration > 0) {
      const target = Model.clamp(s.livePosition + Number(arg), 0, s.duration)
      s.seek(target)
      root.feedback(Model.fmtTime(target))
    } else if (act === "muteToggle" && s) {
      s.setMuted(!s.muted)
      root.feedback(title)
    } else if (act === "volumeDelta" && s) {
      const delta = Number(arg)
      if (delta > 0 && s.muted) s.setMuted(false)
      const nextVol = Model.volumeAfter(s.volume, delta)
      s.setVolume(nextVol)
      root.feedback(SwampTheme.Strings.t("palette.toast.volume").arg(nextVol))
    } else if (act === "openTab") {
      root.openLibraryRequested(arg.tab || "home", arg.sub || "")
    } else if (act === "playOffline" && s) {
      s.playOffline("", "", !!(arg && arg.shuffle))
      root.feedback(SwampTheme.Strings.t("palette.toast.playingOffline"))
    } else if (act === "pinCurrentOffline" && s && s.player && s.player.videoId) {
      s.pinTrack(s.player.videoId)
      root.feedback(SwampTheme.Strings.t("palette.toast.pinnedOffline"))
    } else if (act === "unpinCurrentOffline" && s && s.player && s.player.videoId) {
      s.unpinTrack(s.player.videoId)
      root.feedback(SwampTheme.Strings.t("palette.toast.unpinnedOffline"))
    } else if (act === "pinLikedOffline" && s) {
      s.pinCollection({
        collectionId: "liked",
        kind: "liked",
        title: SwampTheme.Strings.t("library.tab.songs"),
        playlistId: "LM"
      })
      root.feedback(SwampTheme.Strings.t("palette.toast.pinnedOffline"))
    } else if (act === "openMini") {
      root.openMiniRequested()
    } else if (act === "drawer") {
      root.toggleDrawerRequested(String(arg || ""))
    } else if (act === "openDetail") {
      root.openDetailRequested(String(arg || ""))
    } else if (act === "eqPreset" && s) {
      s.applyEqPreset(String(arg || "flat"))
      root.feedback(title)
    } else if (act === "audioSink" && s) {
      s.moveAudioToSink(String(arg || ""))
      root.feedback(SwampTheme.Strings.t("palette.toast.output").arg(title))
    } else if (act === "sleepTimer" && s) {
      s.setSleepTimer(Number(arg))
      root.feedback(title)
    } else if (act === "setSetting" && s) {
      s.saveSetting(arg.key, arg.value)
      root.feedback(title)
    } else if (act === "setArtwork" && s) {
      const style = String(arg || "dial")
      const patch = { artwork: style }
      if (style === "visualizer" && root.settingStr("visualizer", "spectrum") === "off") {
        patch.visualizer = "spectrum"
      }
      if (root.surface === "mini" && root.settingStr("playerSize", "full") !== "full") {
        patch.playerSize = "full"
      }
      s.writeSettings(patch)
      root.feedback(title)
    } else if (act === "toggleSetting" && s) {
      const cur = root.settingBool(arg.key, arg.def)
      const nextVal = !cur
      s.saveSetting(arg.key, nextVal)
      root.feedback(title + " · " + (nextVal ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off")))
    } else if (act === "engineStart" && s) {
      s.startEngine()
      root.feedback(title)
    } else if (act === "engineStop" && s) {
      s.stopEngine()
      root.feedback(title)
    } else if (act === "engineRestart" && s) {
      s.restartEngine()
      root.feedback(title)
    } else if (act === "clearCache" && s) {
      s.clearArtCache(function(ok, data) {
        const n = data ? (data.removed || 0) : 0
        root.feedback(ok
          ? SwampTheme.Strings.tn("settings.engine.clearedImages", n).arg(n)
          : SwampTheme.Strings.t("settings.engine.clearCacheFailed"))
      })
    }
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
