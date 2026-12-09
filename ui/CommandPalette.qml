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
        cmds.push({
          id: "play-toggle",
          category: catPlay,
          title: s.playing ? SwampTheme.Strings.t("transport.pause") : SwampTheme.Strings.t("transport.play"),
          subtitle: s.hasTrack ? s.trackTitle : "",
          glyph: s.playing ? "pause" : "play",
          keywords: "play pause toggle space playback",
          active: s.playing,
          action: "transport",
          arg: "toggle"
        })
      }
      if (s.hasTrack) {
        cmds.push({
          id: "play-next",
          category: catPlay,
          title: SwampTheme.Strings.t("transport.next"),
          subtitle: "",
          glyph: "next",
          keywords: "next skip forward track song",
          active: false,
          action: "transport",
          arg: "next"
        })
        cmds.push({
          id: "play-prev",
          category: catPlay,
          title: SwampTheme.Strings.t("transport.previous"),
          subtitle: "",
          glyph: "previous",
          keywords: "previous prev back track song",
          active: false,
          action: "transport",
          arg: "previous"
        })
      }
      if (qItems.length > 2 && upcomingCount >= 2) {
        cmds.push({
          id: "play-shuffle",
          category: catPlay,
          title: SwampTheme.Strings.t("palette.cmd.shuffleQueue"),
          subtitle: SwampTheme.Strings.tn("palette.upcomingCount", upcomingCount).arg(Commons.I18n.formatNumber(upcomingCount)),
          glyph: "shuffle",
          keywords: "shuffle random mix queue upcoming",
          active: s.shuffled,
          action: "shuffle",
          arg: ""
        })
      }
      cmds.push({
        id: "play-repeat",
        category: catPlay,
        title: SwampTheme.Strings.t("palette.cmd.cycleRepeat"),
        subtitle: Model.repeatLabel(s.repeatMode),
        glyph: s.repeatMode === "ONE" ? "repeat-one" : "repeat",
        keywords: "repeat loop all one off",
        active: s.repeatMode !== "NONE",
        action: "repeat",
        arg: ""
      })
      if (s.hasTrack && s.signedIn) {
        cmds.push({
          id: "play-like",
          category: catPlay,
          title: s.likeStatus === "LIKE" ? SwampTheme.Strings.t("transport.removeLike") : SwampTheme.Strings.t("transport.like"),
          subtitle: s.trackTitle,
          glyph: s.likeStatus === "LIKE" ? "heart-fill" : "heart",
          keywords: "like heart favorite love",
          active: s.likeStatus === "LIKE",
          action: "like",
          arg: ""
        })
        cmds.push({
          id: "play-dislike",
          category: catPlay,
          title: SwampTheme.Strings.t("transport.dislike"),
          subtitle: s.trackTitle,
          glyph: "thumb-down",
          keywords: "dislike thumb down",
          active: s.likeStatus === "DISLIKE",
          action: "dislike",
          arg: ""
        })
      }
      if (s.hasTrack) {
        cmds.push({
          id: "play-radio",
          category: catPlay,
          title: SwampTheme.Strings.t("palette.cmd.startRadio"),
          subtitle: s.trackTitle,
          glyph: "radio",
          keywords: "radio mix similar station",
          active: false,
          action: "radioCurrent",
          arg: ""
        })
        if (s.duration > 0) {
          cmds.push({
            id: "seek-fwd",
            category: catPlay,
            title: SwampTheme.Strings.t("palette.cmd.seekForward"),
            subtitle: "",
            glyph: "forward",
            keywords: "seek forward skip ahead 10s",
            active: false,
            action: "seekDelta",
            arg: 10
          })
          cmds.push({
            id: "seek-back",
            category: catPlay,
            title: SwampTheme.Strings.t("palette.cmd.seekBack"),
            subtitle: "",
            glyph: "back",
            keywords: "seek back rewind 10s",
            active: false,
            action: "seekDelta",
            arg: -10
          })
        }
      }
      cmds.push({
        id: "play-mute",
        category: catPlay,
        title: s.muted ? SwampTheme.Strings.t("transport.unmute") : SwampTheme.Strings.t("transport.mute"),
        subtitle: String(s.volume) + "%",
        glyph: s.muted ? "volume-mute" : "volume-high",
        keywords: "mute unmute silence volume audio",
        active: s.muted,
        action: "muteToggle",
        arg: ""
      })
      cmds.push({
        id: "vol-up",
        category: catPlay,
        title: SwampTheme.Strings.t("palette.cmd.volumeUp"),
        subtitle: String(s.volume) + "%",
        glyph: "volume-high",
        keywords: "volume up louder audio",
        active: false,
        action: "volumeDelta",
        arg: 2
      })
      cmds.push({
        id: "vol-down",
        category: catPlay,
        title: SwampTheme.Strings.t("palette.cmd.volumeDown"),
        subtitle: String(s.volume) + "%",
        glyph: "volume-low",
        keywords: "volume down quieter audio",
        active: false,
        action: "volumeDelta",
        arg: -2
      })
    }

    // ---- Navigation / Tabs ----
    cmds.push({
      id: "nav-search",
      category: catNav,
      title: SwampTheme.Strings.t("palette.cmd.search"),
      subtitle: "/",
      glyph: "search",
      keywords: "search find query home",
      active: false,
      action: "openTab",
      arg: { tab: "search", sub: "" }
    })
    cmds.push({
      id: "nav-home",
      category: catNav,
      title: SwampTheme.Strings.t("nav.home"),
      subtitle: "",
      glyph: "search",
      keywords: "home tab discover",
      active: false,
      action: "openTab",
      arg: { tab: "home", sub: "" }
    })
    cmds.push({
      id: "nav-library",
      category: catNav,
      title: SwampTheme.Strings.t("nav.library"),
      subtitle: "",
      glyph: "list",
      keywords: "library tab playlists songs albums artists",
      active: false,
      action: "openTab",
      arg: { tab: "library", sub: "" }
    })
    cmds.push({
      id: "nav-queue",
      category: catNav,
      title: SwampTheme.Strings.t("nav.queue"),
      subtitle: "",
      glyph: "queue",
      keywords: "queue up next tracks",
      active: false,
      action: "openTab",
      arg: { tab: "queue", sub: "" }
    })
    cmds.push({
      id: "nav-lyrics",
      category: catNav,
      title: SwampTheme.Strings.t("nav.lyrics"),
      subtitle: "",
      glyph: "lyrics",
      keywords: "lyrics synced words",
      active: false,
      action: "openTab",
      arg: { tab: "lyrics", sub: "" }
    })
    cmds.push({
      id: "nav-history",
      category: catNav,
      title: SwampTheme.Strings.t("nav.history"),
      subtitle: "",
      glyph: "sleep",
      keywords: "history recent played",
      active: false,
      action: "openTab",
      arg: { tab: "history", sub: "" }
    })
    cmds.push({
      id: "nav-settings",
      category: catNav,
      title: SwampTheme.Strings.t("nav.settings"),
      subtitle: "",
      glyph: "gear",
      keywords: "settings preferences config",
      active: false,
      action: "openTab",
      arg: { tab: "settings", sub: "" }
    })
    const settingSections = [
      { key: "account", label: SwampTheme.Strings.t("settings.section.account"), glyph: "artist" },
      { key: "appearance", label: SwampTheme.Strings.t("settings.section.appearance"), glyph: "grid" },
      { key: "sound", label: SwampTheme.Strings.t("settings.section.sound"), glyph: "volume-high" },
      { key: "engine", label: SwampTheme.Strings.t("settings.section.engine"), glyph: "gear" }
    ]
    for (let si = 0; si < settingSections.length; si++) {
      const sec = settingSections[si]
      cmds.push({
        id: "nav-settings-" + sec.key,
        category: catNav,
        title: SwampTheme.Strings.t("palette.cmd.settingsSection").arg(sec.label),
        subtitle: "",
        glyph: sec.glyph,
        keywords: "settings " + sec.key + " " + sec.label,
        active: false,
        action: "openTab",
        arg: { tab: "settings", sub: sec.key }
      })
    }
    if (root.surface === "library") {
      cmds.push({
        id: "nav-mini",
        category: catNav,
        title: SwampTheme.Strings.t("nav.backToMini"),
        subtitle: "",
        glyph: "shrink",
        keywords: "mini player compact back",
        active: false,
        action: "openMini",
        arg: ""
      })
    } else {
      cmds.push({
        id: "drawer-queue",
        category: catNav,
        title: SwampTheme.Strings.t("player.quickQueue"),
        subtitle: root.activeDrawer === "queue" ? SwampTheme.Strings.t("palette.state.active") : "",
        glyph: root.activeDrawer === "queue" ? "check" : "queue",
        keywords: "drawer quick queue mini",
        active: root.activeDrawer === "queue",
        action: "drawer",
        arg: "queue"
      })
      cmds.push({
        id: "drawer-eq",
        category: catNav,
        title: SwampTheme.Strings.t("player.equalizer"),
        subtitle: root.activeDrawer === "eq" ? SwampTheme.Strings.t("palette.state.active") : "",
        glyph: root.activeDrawer === "eq" ? "check" : "more",
        keywords: "drawer eq equalizer bands",
        active: root.activeDrawer === "eq",
        action: "drawer",
        arg: "eq"
      })
      cmds.push({
        id: "drawer-sleep",
        category: catNav,
        title: SwampTheme.Strings.t("player.sleepTimer"),
        subtitle: root.activeDrawer === "sleep" ? SwampTheme.Strings.t("palette.state.active") : "",
        glyph: root.activeDrawer === "sleep" ? "check" : "sleep",
        keywords: "drawer sleep timer",
        active: root.activeDrawer === "sleep",
        action: "drawer",
        arg: "sleep"
      })
      cmds.push({
        id: "drawer-output",
        category: catNav,
        title: SwampTheme.Strings.t("player.pipewireOutput"),
        subtitle: root.activeDrawer === "output" ? SwampTheme.Strings.t("palette.state.active") : "",
        glyph: root.activeDrawer === "output" ? "check" : "output",
        keywords: "drawer pipewire output audio sink",
        active: root.activeDrawer === "output",
        action: "drawer",
        arg: "output"
      })
    }

    // ---- Playlists ----
    const playlists = (s && Array.isArray(s.cachedPlaylists)) ? s.cachedPlaylists : []
    for (let pi = 0; pi < playlists.length; pi++) {
      const pl = playlists[pi]
      cmds.push({
        id: "pl-" + pl.browseId,
        category: catPlaylist,
        title: pl.title,
        subtitle: pl.subtitle || "",
        glyph: "list",
        keywords: "playlist pl library " + pl.title,
        active: false,
        action: "openDetail",
        arg: pl.browseId
      })
    }

    // ---- Equalizer Presets & Controls ----
    if (s) {
      const eqOn = root.settingBool("eqEnabled", false)
      const eqCur = root.settingStr("eqPreset", "flat")
      const eqKeys = ["flat", "bass", "treble", "vocal", "loudness"]
      for (let ei = 0; ei < eqKeys.length; ei++) {
        const key = eqKeys[ei]
        const preset = Model.EQ_PRESETS[key]
        cmds.push({
          id: "eq-preset-" + key,
          category: catEq,
          title: SwampTheme.Strings.t("palette.cmd.eqPreset").arg(preset.label),
          subtitle: eqOn && eqCur === key ? SwampTheme.Strings.t("palette.state.active") : "",
          glyph: eqOn && eqCur === key ? "check" : "more",
          keywords: "eq equalizer preset " + key + " " + preset.label,
          active: eqOn && eqCur === key,
          action: "eqPreset",
          arg: key
        })
      }
      cmds.push({
        id: "eq-toggle",
        category: catEq,
        title: SwampTheme.Strings.t("settings.sound.eqEnabled"),
        subtitle: eqOn ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "more",
        keywords: "eq equalizer toggle enable disable",
        active: eqOn,
        action: "toggleSetting",
        arg: { key: "eqEnabled", def: false }
      })
      const eqLoud = root.settingBool("eqLoudness", false)
      cmds.push({
        id: "eq-loudness",
        category: catEq,
        title: SwampTheme.Strings.t("settings.sound.eqLoudness"),
        subtitle: eqLoud ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "more",
        keywords: "eq loudness compressor dynamics",
        active: eqLoud,
        action: "toggleSetting",
        arg: { key: "eqLoudness", def: false }
      })
    }

    // ---- PipeWire Audio Outputs ----
    const sinks = (s && Array.isArray(s.audioSinks)) ? s.audioSinks : []
    for (let oi = 0; oi < sinks.length; oi++) {
      const sk = sinks[oi]
      const chosen = !!s && ((s.selectedSink && s.selectedSink === sk.name) || (!s.selectedSink && sk.isDefault))
      cmds.push({
        id: "sink-" + sk.name,
        category: catOutput,
        title: sk.isDefault ? SwampTheme.Strings.t("drawer.defaultSink").arg(sk.label) : sk.label,
        subtitle: chosen ? SwampTheme.Strings.t("palette.state.active") : "",
        glyph: chosen ? "check" : "output",
        keywords: "output audio sink pipewire device speaker headphones " + sk.label + " " + sk.name,
        active: chosen,
        action: "audioSink",
        arg: sk.name
      })
    }

    // ---- Sleep Timer ----
    if (s) {
      for (let ti = 0; ti < Model.SLEEP_OPTIONS.length; ti++) {
        const opt = Model.SLEEP_OPTIONS[ti]
        if (opt.minutes < 0 && !s.hasTrack) continue
        const label = opt.minutes === 0
          ? SwampTheme.Strings.t("drawer.sleepOff")
          : (opt.minutes < 0 ? SwampTheme.Strings.t("drawer.sleepAfterTrack") : opt.label)
        const isCurrent = (opt.minutes === 0 && !s.sleepEndOfTrack && s.sleepMinutes === 0)
          || (opt.minutes < 0 && s.sleepEndOfTrack)
          || (opt.minutes > 0 && s.sleepMinutes === opt.minutes)
        cmds.push({
          id: "sleep-" + opt.minutes,
          category: catSleep,
          title: SwampTheme.Strings.t("palette.cmd.sleepTimer").arg(label),
          subtitle: isCurrent ? SwampTheme.Strings.t("palette.state.active") : "",
          glyph: isCurrent ? "check" : "sleep",
          keywords: "sleep timer stop pause " + label + " " + opt.minutes,
          active: isCurrent && opt.minutes !== 0,
          action: "sleepTimer",
          arg: opt.minutes
        })
      }
    }

    // ---- Visualizer & Appearance ----
    if (s) {
      const curViz = root.settingStr("visualizer", "spectrum")
      const vizModes = [
        { k: "spectrum", l: SwampTheme.Strings.t("settings.appearance.visualizerSpectrum") },
        { k: "waveform", l: SwampTheme.Strings.t("settings.appearance.visualizerWaveform") },
        { k: "radial", l: SwampTheme.Strings.t("settings.appearance.visualizerRadial") },
        { k: "off", l: SwampTheme.Strings.t("settings.appearance.visualizerOff") }
      ]
      for (let vi = 0; vi < vizModes.length; vi++) {
        const vm = vizModes[vi]
        cmds.push({
          id: "viz-" + vm.k,
          category: catVis,
          title: SwampTheme.Strings.t("palette.cmd.visualizerMode").arg(vm.l),
          subtitle: curViz === vm.k ? SwampTheme.Strings.t("palette.state.active") : "",
          glyph: curViz === vm.k ? "check" : "radio",
          keywords: "visualizer vis spectrum waveform radial halo audio " + vm.k + " " + vm.l,
          active: curViz === vm.k,
          action: "setSetting",
          arg: { key: "visualizer", value: vm.k }
        })
      }

      const curArt = root.settingStr("artwork", "dial")
      const artModes = [
        { k: "dial", l: SwampTheme.Strings.t("settings.appearance.cdWheel"), g: "album" },
        { k: "flow", l: SwampTheme.Strings.t("settings.appearance.coverFlow"), g: "grid" },
        { k: "visualizer", l: SwampTheme.Strings.t("settings.appearance.visualizerShowcase"), g: "radio" }
      ]
      for (let ai = 0; ai < artModes.length; ai++) {
        const am = artModes[ai]
        cmds.push({
          id: "art-" + am.k,
          category: catApp,
          title: SwampTheme.Strings.t("palette.cmd.artworkStyle").arg(am.l),
          subtitle: curArt === am.k ? SwampTheme.Strings.t("palette.state.active") : "",
          glyph: curArt === am.k ? "check" : am.g,
          keywords: "artwork showcase style cd wheel cover flow visualizer " + am.k + " " + am.l,
          active: curArt === am.k,
          action: "setArtwork",
          arg: am.k
        })
      }

      const curSize = root.settingStr("playerSize", "full")
      const sizes = [
        { k: "full", l: SwampTheme.Strings.t("settings.appearance.sizeFull") },
        { k: "compact", l: SwampTheme.Strings.t("settings.appearance.sizeCompact") },
        { k: "small", l: SwampTheme.Strings.t("settings.appearance.sizeSmall") }
      ]
      for (let szi = 0; szi < sizes.length; szi++) {
        const sz = sizes[szi]
        cmds.push({
          id: "size-" + sz.k,
          category: catApp,
          title: SwampTheme.Strings.t("palette.cmd.playerSize").arg(sz.l),
          subtitle: curSize === sz.k ? SwampTheme.Strings.t("palette.state.active") : "",
          glyph: curSize === sz.k ? "check" : (sz.k === "full" ? "expand" : "shrink"),
          keywords: "size player mini full compact small " + sz.k,
          active: curSize === sz.k,
          action: "setSetting",
          arg: { key: "playerSize", value: sz.k }
        })
      }

      const bloomOn = root.settingBool("albumColors", true)
      cmds.push({
        id: "app-bloom",
        category: catApp,
        title: SwampTheme.Strings.t("settings.appearance.albumColors"),
        subtitle: bloomOn ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "design",
        keywords: "album colors bloom accent theme",
        active: bloomOn,
        action: "toggleSetting",
        arg: { key: "albumColors", def: true }
      })

      const blurOn = root.settingBool("desktopBlur", true)
      cmds.push({
        id: "app-blur",
        category: catApp,
        title: SwampTheme.Strings.t("settings.appearance.desktopBlur"),
        subtitle: blurOn ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "design",
        keywords: "blur frosted glass hyprland",
        active: blurOn,
        action: "toggleSetting",
        arg: { key: "desktopBlur", def: true }
      })

      const calmOn = root.settingStr("motion", "full") === "reduced"
      cmds.push({
        id: "app-motion",
        category: catApp,
        title: SwampTheme.Strings.t("settings.appearance.motionCalm"),
        subtitle: calmOn ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "design",
        keywords: "motion reduced calm animations",
        active: calmOn,
        action: "setSetting",
        arg: { key: "motion", value: calmOn ? "full" : "reduced" }
      })

      // ---- Sound & Engine Settings ----
      const normOn = root.settingBool("normalizeLoudness", true)
      cmds.push({
        id: "snd-norm",
        category: catSettings,
        title: SwampTheme.Strings.t("settings.sound.normalizeLoudness"),
        subtitle: normOn ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "volume-high",
        keywords: "normalize loudness lufs gain volume",
        active: normOn,
        action: "toggleSetting",
        arg: { key: "normalizeLoudness", def: true }
      })

      const trimOn = root.settingBool("trimSilence", false)
      cmds.push({
        id: "snd-trim",
        category: catSettings,
        title: SwampTheme.Strings.t("settings.sound.trimSilence"),
        subtitle: trimOn ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "volume-low",
        keywords: "trim silence gapless intro outro",
        active: trimOn,
        action: "toggleSetting",
        arg: { key: "trimSilence", def: false }
      })

      const curXfade = root.settingStr("crossfadeSecs", "0")
      const xfades = [
        { k: "0", l: SwampTheme.Strings.t("settings.sound.crossfadeOff") },
        { k: "2", l: "2s" }, { k: "4", l: "4s" }, { k: "6", l: "6s" },
        { k: "8", l: "8s" }, { k: "12", l: "12s" }
      ]
      for (let xi = 0; xi < xfades.length; xi++) {
        const xf = xfades[xi]
        cmds.push({
          id: "xfade-" + xf.k,
          category: catSettings,
          title: SwampTheme.Strings.t("palette.cmd.crossfade").arg(xf.l),
          subtitle: curXfade === xf.k ? SwampTheme.Strings.t("palette.state.active") : "",
          glyph: curXfade === xf.k ? "check" : "shuffle",
          keywords: "crossfade fade blend transition " + xf.l,
          active: curXfade === xf.k && xf.k !== "0",
          action: "setSetting",
          arg: { key: "crossfadeSecs", value: xf.k }
        })
      }

      const notifyOn = root.settingBool("notify", true)
      cmds.push({
        id: "snd-notify",
        category: catSettings,
        title: SwampTheme.Strings.t("settings.sound.notify"),
        subtitle: notifyOn ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "note",
        keywords: "notify notifications desktop popup",
        active: notifyOn,
        action: "toggleSetting",
        arg: { key: "notify", def: true }
      })

      const keysOn = root.settingBool("globalKeys", true)
      cmds.push({
        id: "eng-keys",
        category: catSettings,
        title: SwampTheme.Strings.t("settings.engine.globalKeys"),
        subtitle: keysOn ? SwampTheme.Strings.t("palette.state.on") : SwampTheme.Strings.t("palette.state.off"),
        glyph: "gear",
        keywords: "global hotkeys shortcuts hyprland",
        active: keysOn,
        action: "toggleSetting",
        arg: { key: "globalKeys", def: true }
      })

      const isStopped = s.engine && s.engine.status === "stopped"
      cmds.push({
        id: "eng-start-stop",
        category: catSettings,
        title: isStopped ? SwampTheme.Strings.t("settings.engine.start") : SwampTheme.Strings.t("settings.engine.stop"),
        subtitle: "",
        glyph: "gear",
        keywords: "engine daemon start stop",
        active: false,
        action: isStopped ? "engineStart" : "engineStop",
        arg: ""
      })
      cmds.push({
        id: "eng-restart",
        category: catSettings,
        title: SwampTheme.Strings.t("settings.engine.restart"),
        subtitle: "",
        glyph: "gear",
        keywords: "engine daemon restart reload",
        active: false,
        action: "engineRestart",
        arg: ""
      })
      cmds.push({
        id: "eng-clear-cache",
        category: catSettings,
        title: SwampTheme.Strings.t("settings.engine.clearArtCache"),
        subtitle: "",
        glyph: "gear",
        keywords: "clear artwork cache images disk",
        active: false,
        action: "clearCache",
        arg: ""
      })

      // ---- Offline Caching ----
      cmds.push({
        id: "offline-open",
        category: catOffline,
        title: SwampTheme.Strings.t("palette.cmd.openOffline"),
        subtitle: s.offlineTrackCount > 0
          ? SwampTheme.Strings.t("offline.summary").arg(s.offlineTrackCount).arg(Model.formatBytes(s.offlineTotalBytes))
          : "",
        glyph: "download",
        keywords: "offline cache downloaded local pinned library",
        active: false,
        action: "openTab",
        arg: { tab: "library", sub: "offline" }
      })
      if (s.offlineTrackCount > 0) {
        cmds.push({
          id: "offline-play",
          category: catOffline,
          title: SwampTheme.Strings.t("palette.cmd.playOffline"),
          subtitle: SwampTheme.Strings.t("offline.summary").arg(s.offlineTrackCount).arg(Model.formatBytes(s.offlineTotalBytes)),
          glyph: "play",
          keywords: "play offline local cached tracks",
          active: false,
          action: "playOffline",
          arg: { shuffle: false }
        })
        cmds.push({
          id: "offline-shuffle",
          category: catOffline,
          title: SwampTheme.Strings.t("palette.cmd.shuffleOffline"),
          subtitle: SwampTheme.Strings.t("offline.summary").arg(s.offlineTrackCount).arg(Model.formatBytes(s.offlineTotalBytes)),
          glyph: "shuffle",
          keywords: "shuffle offline local cached tracks",
          active: false,
          action: "playOffline",
          arg: { shuffle: true }
        })
      }
      if (s.hasTrack && s.player && s.player.videoId) {
        const curOff = s.isTrackOffline(s.player.videoId)
        cmds.push({
          id: "offline-pin-current",
          category: catOffline,
          title: curOff
            ? SwampTheme.Strings.t("palette.cmd.unpinCurrentOffline")
            : SwampTheme.Strings.t("palette.cmd.pinCurrentOffline"),
          subtitle: s.trackTitle,
          glyph: curOff ? "check" : "download",
          keywords: "pin unpin save download offline current track song",
          active: curOff,
          action: curOff ? "unpinCurrentOffline" : "pinCurrentOffline",
          arg: ""
        })
      }
      if (s.signedIn) {
        const likedOff = s.isCollectionPinned("liked")
        cmds.push({
          id: "offline-pin-liked",
          category: catOffline,
          title: SwampTheme.Strings.t("palette.cmd.pinLikedOffline"),
          subtitle: likedOff ? SwampTheme.Strings.t("palette.state.active") : "",
          glyph: likedOff ? "check" : "download",
          keywords: "pin download liked songs offline cache",
          active: likedOff,
          action: "pinLikedOffline",
          arg: ""
        })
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
