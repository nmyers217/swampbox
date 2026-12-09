import QtQuick
import Quickshell
import Quickshell.Io
import Quickshell.Services.Pipewire
import qs.Commons
import "lib/Model.js" as Model
import "lib" as Lib
import "ui" as UI

// Singleton shell service for ogremagi.swampbox.
// Talks JSON-lines over Unix socket to the detached native Rust `swampbox daemon`,
// owns reactive PipeWire output discovery, sleep timer, desktop notifications,
// album-art color extraction, frosted-glass blur, and conflict-safe Hyprland hotkeys.
Item {
  id: root

  readonly property string pluginId: Model.PLUGIN_ID
  readonly property string binPath: String(Qt.resolvedUrl("bin/swampbox")).replace(/^file:\/\//, "")
  readonly property string runtimeDir: (Quickshell.env("XDG_RUNTIME_DIR") || "/tmp") + "/" + pluginId
  readonly property string socketPath: runtimeDir + "/bridge.sock"

  // Settings mirrored from shell.json via BarWidget and written back via shell.updateEntryInline
  property var shell: null
  property var settings: ({})
  property var pendingSettings: ({})
  property bool settingsLoaded: false

  function setting(name, fallback) {
    const val = settings ? settings[name] : undefined
    return (val === undefined || val === null) ? fallback : val
  }

  function saveSetting(key, value) {
    const patch = {}
    patch[key] = value
    writeSettings(patch)
  }

  function writeSettings(changes) {
    pendingSettings = Object.assign({}, pendingSettings, changes)
    pendingSettingsTimer.restart()
    const next = Object.assign({}, settings, changes)
    settingsLoaded = true
    settings = next
    if (shell && typeof shell.updateEntryInline === "function") {
      shell.updateEntryInline(pluginId, next)
    }
    syncDaemonConfig()
  }

  function adoptSettings(incoming) {
    if (!incoming) return
    settingsLoaded = true
    settings = Object.assign({}, incoming, pendingSettings)
    syncDaemonConfig()
  }

  Timer {
    id: pendingSettingsTimer
    interval: 4000
    onTriggered: root.pendingSettings = ({})
  }

  // ---- Connection & daemon state -----------------------------------------
  readonly property bool connected: bridge.connected
  property string artBaseUrl: ""
  property var engine: ({ status: "stopped", error: "", pid: 0, version: "" })
  property var account: ({ signedIn: false, premium: false, name: "", email: "", avatar: "", delegatedSessionId: "" })
  property var accountDetails: ({ name: "", email: "", avatar: "" })
  property var channels: []
  property var player: ({
    state: "idle",
    videoId: "",
    title: "",
    artist: "",
    artists: [],
    album: null,
    thumb: "",
    position: 0,
    duration: 0,
    at: 0,
    playing: false,
    buffering: false,
    ended: false,
    volume: 100,
    muted: false,
    repeat: "NONE",
    shuffle: false,
    like: "INDIFFERENT",
    audioItag: "",
    offline: false,
    index: -1,
    queueLength: 0,
    canNext: false,
    canPrev: false
  })
  property var queue: ({ items: [], automix: [], index: -1, more: false, version: 0 })
  property var offline: ({
    trackIds: [],
    tracks: [],
    collections: [],
    totalBytes: 0,
    trackCount: 0,
    maxBytes: 2147483648,
    downloading: false,
    pendingCount: 0,
    activeVideoId: "",
    completedCount: 0,
    totalQueued: 0,
    failedCount: 0,
    lastError: ""
  })
  property var _offlineTrackSet: ({})
  property var _offlineCollectionMap: ({})

  readonly property bool engineReady: engine.status === "ready"
  readonly property bool engineStarting: engine.status === "starting"
  readonly property bool signingIn: engine.status === "signin"
  readonly property bool signedIn: account.signedIn === true
  readonly property string accountKey: (signedIn ? "1" : "0") + ":" + String(account.delegatedSessionId || "")
  readonly property bool premium: account.premium === true
  readonly property bool hasTrack: !!player.videoId
  readonly property bool playing: player.playing === true
  readonly property bool buffering: player.buffering === true
  readonly property string trackTitle: player.title || ""
  readonly property string trackArtist: player.artist || Model.artistsText(player.artists)
  readonly property string trackThumb: player.thumb || ""
  readonly property real duration: Number(player.duration) || 0
  readonly property int volume: Number(player.volume) || 0
  readonly property bool muted: player.muted === true
  readonly property string repeatMode: player.repeat || "NONE"
  readonly property bool shuffled: player.shuffle === true
  readonly property string likeStatus: player.like || "INDIFFERENT"
  readonly property string qualityText: Model.qualityLabel(player.audioItag)
  readonly property bool offlinePlaying: player.offline === true
  readonly property int offlineTrackCount: Number(offline.trackCount) || 0
  readonly property real offlineTotalBytes: Number(offline.totalBytes) || 0
  readonly property bool offlineDownloading: offline.downloading === true
  readonly property int offlinePendingCount: Number(offline.pendingCount) || 0
  readonly property int offlineCompletedCount: Number(offline.completedCount) || 0
  readonly property int offlineTotalQueued: Number(offline.totalQueued) || 0
  readonly property string offlineLastError: String(offline.lastError || "")

  function applyOffline(data) {
    if (!data || typeof data !== "object") return
    offline = data
    const tMap = {}
    const ids = Array.isArray(data.trackIds) ? data.trackIds : []
    for (let i = 0; i < ids.length; i++) {
      if (ids[i]) tMap[String(ids[i])] = true
    }
    _offlineTrackSet = tMap
    const cMap = {}
    const cols = Array.isArray(data.collections) ? data.collections : []
    for (let j = 0; j < cols.length; j++) {
      if (cols[j] && cols[j].id) cMap[String(cols[j].id)] = cols[j]
    }
    _offlineCollectionMap = cMap
  }

  function isTrackOffline(videoId) {
    return !!videoId && !!_offlineTrackSet[String(videoId)]
  }

  function isCollectionPinned(collectionId) {
    return !!collectionId && !!_offlineCollectionMap[String(collectionId)]
  }

  function offlineCollection(collectionId) {
    return collectionId ? (_offlineCollectionMap[String(collectionId)] || null) : null
  }

  // Live position clock (ticks at 1 Hz only while playing and at least one UI surface observes it)
  property int positionObservers: 0
  property real livePosition: 0
  property double _seekHoldUntil: 0
  property real _seekHoldPos: 0
  property string _seekHoldVid: ""

  // Live audio visualizer (on-demand 30 Hz spectrum & waveform from daemon PCM tap)
  property int visualizerObservers: 0
  property var visualizerBars: []
  property var visualizerWave: []
  property bool _visualizerSubscribed: false
  readonly property bool wantVisualizer: connected && visualizerObservers > 0

  onWantVisualizerChanged: syncVisualizerSubscription()

  function syncVisualizerSubscription() {
    const want = wantVisualizer
    if (want === _visualizerSubscribed) return
    _visualizerSubscribed = want
    if (!want) {
      visualizerBars = []
      visualizerWave = []
    }
    if (bridge.connected) {
      rpc("visualizer.subscribe", { enabled: want })
    }
  }

  function refreshPosition() {
    livePosition = Model.positionAt(player, Date.now())
  }

  onPlayerChanged: refreshPosition()

  Timer {
    id: clockTimer
    interval: 1000
    repeat: true
    running: root.playing && !root.buffering && root.positionObservers > 0
    onTriggered: root.refreshPosition()
  }

  // ---- Album colour extraction & desktop frosted glass -------------------
  readonly property bool albumColorsEnabled: String(setting("albumColors", true)) !== "false"
  readonly property alias albumColor: colorSampler
  readonly property alias glass: glassBlur

  UI.AlbumColor {
    id: colorSampler
    source: root.albumColorsEnabled ? root.trackThumb : ""
  }

  UI.GlassBlur {
    id: glassBlur
    svc: root
  }

  // ---- Reactive PipeWire audio output sinks (zero polling) ---------------
  // Mirrors Omarchy's first-party audio panel: never access PwNode.properties
  // before a node is bound; snapshot plain JS objects for UI repeaters.
  readonly property var pwNodes: Pipewire.nodes ? Pipewire.nodes.values : []
  readonly property var pwDefaultSink: Pipewire.defaultAudioSink
  property string selectedSink: ""

  readonly property var audioSinks: {
    const nodes = pwNodes || []
    const names = []
    for (let i = 0; i < nodes.length; i++) {
      if (nodes[i] && nodes[i].name) names.push(String(nodes[i].name))
    }
    const out = []
    const defName = pwDefaultSink && pwDefaultSink.name ? String(pwDefaultSink.name) : ""
    for (let j = 0; j < nodes.length; j++) {
      const n = nodes[j]
      if (!n || !n.isSink || n.isStream) continue
      const nm = String(n.name || "")
      if (!nm) continue
      if (typeof AudioNodes !== "undefined" && AudioNodes.platformHides && AudioNodes.platformHides(nm, names)) continue
      const label = String(n.nickname || n.description || nm)
      out.push({ name: nm, label: label, isDefault: nm === defName })
    }
    return out
  }

  function moveAudioToSink(sinkName) {
    if (!sinkName) return
    selectedSink = sinkName
    rpc("audio.move", { sink: sinkName }, function(ok, data, err) {
      if (!ok) console.warn("Swampbox: audio.move failed:", err)
    })
  }

  // ---- Sleep timer with smooth 8-second fade-out -------------------------
  property int sleepMinutes: 0          // 0 = off, -1 = end of track, >0 = countdown
  property real sleepEndsAtMs: 0
  property int sleepRemainingSec: 0
  property bool sleepEndOfTrack: false
  property string _sleepTrackId: ""
  property int _preFadeVolume: -1

  function setSleepTimer(minutes) {
    sleepFadeTimer.stop()
    if (_preFadeVolume >= 0) {
      setVolume(_preFadeVolume)
      _preFadeVolume = -1
    }
    sleepMinutes = minutes
    if (minutes === 0) {
      sleepEndsAtMs = 0
      sleepRemainingSec = 0
      sleepEndOfTrack = false
      _sleepTrackId = ""
    } else if (minutes < 0) {
      sleepEndsAtMs = 0
      sleepRemainingSec = 0
      sleepEndOfTrack = true
      _sleepTrackId = player.videoId || ""
    } else {
      sleepEndOfTrack = false
      sleepEndsAtMs = Date.now() + minutes * 60 * 1000
      sleepRemainingSec = minutes * 60
    }
  }

  Timer {
    id: sleepCountdownTimer
    interval: 1000
    repeat: true
    running: root.sleepMinutes > 0 && root.sleepEndsAtMs > 0
    onTriggered: {
      const left = Math.max(0, Math.ceil((root.sleepEndsAtMs - Date.now()) / 1000))
      root.sleepRemainingSec = left
      if (left <= 0) {
        root.sleepMinutes = 0
        root.sleepEndsAtMs = 0
        root.beginSleepFade()
      }
    }
  }

  function beginSleepFade() {
    if (!playing) return
    _preFadeVolume = volume
    sleepFadeTimer.stepsLeft = 8
    sleepFadeTimer.start()
  }

  Timer {
    id: sleepFadeTimer
    property int stepsLeft: 0
    interval: 900
    repeat: true
    onTriggered: {
      stepsLeft--
      if (stepsLeft <= 0) {
        stop()
        transport("pause")
        if (root._preFadeVolume >= 0) {
          const restore = root._preFadeVolume
          root._preFadeVolume = -1
          Qt.callLater(function() { root.setVolume(restore) })
        }
      } else {
        const nextVol = Math.max(0, Math.round((root._preFadeVolume * stepsLeft) / 8))
        root.setVolume(nextVol)
      }
    }
  }

  // ---- Desktop notifications (markup-neutralized, with cached artwork) ---
  property string _lastNotifiedId: ""

  function sendTrackNotification(title, artist, iconPath) {
    const cmd = [
      "/usr/bin/notify-send",
      "-a", "Swampbox",
      "-u", "low",
      "-t", "4000",
      "-h", "string:x-canonical-private-synchronous:swampbox-track"
    ]
    if (iconPath) {
      cmd.push("-i", iconPath)
      cmd.push("-h", "string:image-path:" + iconPath)
    }
    cmd.push(title, artist)
    Quickshell.execDetached(cmd)
  }

  function maybeNotifyTrack(nextPlayer) {
    if (String(setting("notify", true)) === "false") return
    if (!nextPlayer || !nextPlayer.videoId || !nextPlayer.playing || nextPlayer.ad) return
    if (nextPlayer.videoId === _lastNotifiedId) return
    _lastNotifiedId = nextPlayer.videoId

    const vid = nextPlayer.videoId
    const title = Model.plainText(nextPlayer.title || "Now Playing")
    const artist = Model.plainText(nextPlayer.artist || Model.artistsText(nextPlayer.artists) || "YouTube Music")
    const thumb = String(nextPlayer.thumb || "")

    if (thumb !== "" && connected) {
      rpc("art", { url: thumb }, function(ok, data) {
        if (root._lastNotifiedId !== vid) return
        const localPath = (ok && data && data.path) ? String(data.path) : ""
        root.sendTrackNotification(title, artist, localPath)
      })
    } else {
      sendTrackNotification(title, artist, "")
    }
  }

  // ---- Conflict-safe runtime Hyprland global hotkeys ---------------------
  readonly property bool wantGlobalKeys: String(setting("globalKeys", true)) !== "false"

  onWantGlobalKeysChanged: syncGlobalKeys()

  // Debounced timer handles both startup (avoids racing with the previous
  // instance's Component.onDestruction KEYS_OFF_LUA during a live plugin reload)
  // and Hyprland config reloads (notified by the daemon's socket2 watcher).
  Timer {
    id: keysSyncTimer
    interval: 350
    repeat: false
    running: true
    onTriggered: root.syncGlobalKeys()
  }

  function syncGlobalKeys() {
    if (!wantGlobalKeys) {
      Quickshell.execDetached(["/usr/bin/hyprctl", "eval", Model.KEYS_OFF_LUA])
      return
    }
    bindsQuery.running = false
    bindsQuery.running = true
  }

  Process {
    id: bindsQuery
    command: ["/usr/bin/hyprctl", "-j", "binds"]
    stdout: StdioCollector {
      waitForEnd: true
      onStreamFinished: {
        let existing = []
        try { existing = JSON.parse(text) } catch (e) { existing = [] }
        const lua = Model.globalKeysLua(root.binPath, existing)
        Quickshell.execDetached(["/usr/bin/hyprctl", "eval", lua])
      }
    }
  }

  // ---- Unix socket JSON-RPC client & daemon launcher ---------------------
  property int _nextReqId: 1
  property var _callbacks: ({})
  property bool _daemonSpawnAttempted: false
  property bool startingDaemon: false

  Timer {
    id: spawnCooldownTimer
    interval: 10000
    repeat: false
    onTriggered: {
      if (!root.connected) {
        root._daemonSpawnAttempted = false
        root.startingDaemon = false
      }
    }
  }

  Lib.BridgeSocket {
    id: bridge
    path: root.socketPath

    onConnectedChanged: {
      if (connected) {
        root._daemonSpawnAttempted = false
        root.startingDaemon = false
        spawnCooldownTimer.stop()
        root.sendHello()
      } else {
        root.engine = Object.assign({}, root.engine, { status: "stopped" })
        root.player = Object.assign({}, root.player, { state: "idle", playing: false, buffering: false })
        root._visualizerSubscribed = false
        root.visualizerBars = []
        root.visualizerWave = []
        root.maybeSpawnDaemon(false)
      }
    }

    onRead: function(line) {
      root.handleBridgeLine(line)
    }
  }

  Timer {
    id: daemonStartDelay
    interval: 1500
    repeat: false
    running: true
    onTriggered: {
      if (!root.connected) root.maybeSpawnDaemon(false)
    }
  }

  function maybeSpawnDaemon(force) {
    if (connected) return
    if (!force && _daemonSpawnAttempted) return
    _daemonSpawnAttempted = true
    startingDaemon = true
    spawnCooldownTimer.restart()
    Quickshell.execDetached([
      "/usr/bin/bash",
      "-lc",
      "systemctl --user reset-failed ogremagi-swampbox-engine >/dev/null 2>&1 || true; exec systemd-run --user --unit=ogremagi-swampbox-engine --collect --quiet \"$1\" daemon",
      "swampbox-launch",
      root.binPath
    ])
  }

  function rpc(op, args, callback) {
    if (!bridge.connected) {
      maybeSpawnDaemon(false)
      if (callback) callback(false, null, "bridge-down")
      return 0
    }
    const id = _nextReqId++
    if (callback) _callbacks[id] = callback
    const payload = JSON.stringify({ id: id, op: op, args: args || {} }) + "\n"
    bridge.write(payload)
    bridge.flush()
    return id
  }

  function sendHello() {
    rpc("hello", {}, function(ok, data) {
      if (!ok || !data) return
      if (data.artBaseUrl) root.artBaseUrl = String(data.artBaseUrl)
      if (data.engine) root.engine = data.engine
      if (data.account) root.account = data.account
      if (data.channels) root.channels = data.channels
      if (data.player) root.player = data.player
      if (data.queue) root.queue = data.queue
      if (data.offline) root.applyOffline(data.offline)
      root.syncDaemonConfig()
      root.syncVisualizerSubscription()

      if (root.engine.status === "stopped" && String(root.setting("autostart", false)) === "true") {
        root.startEngine()
      } else if (root.engineReady && root.signedIn && !root.accountDetails.name) {
        root.refreshAccountDetails()
      }
    })
  }

  function syncDaemonConfig() {
    if (!connected) return
    const idleRaw = setting("idleStopMinutes", 10)
    const idleParsed = Number(idleRaw)
    const xfadeParsed = Number(setting("crossfadeSecs", 0))
    const offlineMaxParsed = Number(setting("offlineMaxMb", 2048))
    rpc("start.set", {
      startPaused: String(setting("startPaused", false)) === "true",
      startVolume: String(setting("startVolume", "last")),
      idleStopMinutes: isNaN(idleParsed) ? 10 : Math.max(0, Math.round(idleParsed)),
      normalizeLoudness: String(setting("normalizeLoudness", true)) !== "false",
      crossfadeSecs: isNaN(xfadeParsed) ? 0 : Math.max(0, Math.min(12, Math.round(xfadeParsed))),
      trimSilence: String(setting("trimSilence", false)) === "true",
      offlineMaxMb: isNaN(offlineMaxParsed) ? 2048 : Math.max(0, Math.round(offlineMaxParsed))
    })
    applySavedEq()
  }

  function applySavedEq() {
    if (!connected || !engineReady) return
    const enabled = String(setting("eqEnabled", false)) === "true"
    const loudness = String(setting("eqLoudness", false)) === "true"
    const preamp = Number(setting("eqPreamp", 0)) || 0
    const bands = Model.parseEqBands(setting("eqBands", "[0,0,0,0,0,0,0,0,0,0]"))
    rpc("eq.set", { enabled: enabled, bands: bands, preamp: preamp, loudness: loudness })
  }

  function applyEqPreset(key) {
    const p = Model.EQ_PRESETS[key]
    if (!p) return
    writeSettings({
      eqEnabled: true,
      eqPreset: key,
      eqBands: JSON.stringify(p.bands),
      eqPreamp: p.preamp
    })
  }

  function handleBridgeLine(raw) {
    let msg = null
    try { msg = JSON.parse(raw) } catch (e) { return }
    if (!msg) return

    if (msg.id !== undefined && msg.id !== null) {
      const cb = _callbacks[msg.id]
      if (cb) {
        delete _callbacks[msg.id]
        cb(msg.ok === true, msg.data, msg.error || msg.message || "")
      }
      return
    }

    if (msg.event === "engine" && msg.data) {
      const prevStatus = engine.status
      engine = msg.data
      if (engine.artBaseUrl) artBaseUrl = String(engine.artBaseUrl)
      if (prevStatus !== "ready" && engine.status === "ready") {
        applySavedEq()
        if (signedIn) refreshAccountDetails()
      }
    } else if (msg.event === "account" && msg.data) {
      account = msg.data
      if (account.signedIn) {
        accountDetails = ({
          name: account.name || "",
          email: account.email || "",
          avatar: account.avatar || ""
        })
      } else {
        accountDetails = ({ name: "", email: "", avatar: "" })
      }
    } else if (msg.event === "channels" && msg.data) {
      channels = Array.isArray(msg.data) ? msg.data : []
    } else if (msg.event === "player" && msg.data) {
      const prevVid = player.videoId
      let incoming = msg.data
      if (_seekHoldUntil > 0 && Date.now() < _seekHoldUntil && incoming.videoId === _seekHoldVid) {
        const incPos = Number(incoming.position) || 0
        if (Math.abs(incPos - _seekHoldPos) <= 2.5) {
          _seekHoldUntil = 0
        } else {
          incoming = Object.assign({}, incoming, { position: _seekHoldPos, atMs: Date.now() })
        }
      } else if (_seekHoldUntil > 0) {
        _seekHoldUntil = 0
      }
      player = incoming
      if (sleepEndOfTrack && _sleepTrackId && player.videoId && player.videoId !== _sleepTrackId) {
        sleepEndOfTrack = false
        sleepMinutes = 0
        _sleepTrackId = ""
        transport("pause")
      }
      if (player.videoId !== prevVid || player.playing) {
        maybeNotifyTrack(player)
      }
    } else if (msg.event === "hypr.reloaded") {
      if (wantGlobalKeys) keysSyncTimer.restart()
    } else if (msg.event === "visualizer" && msg.data) {
      if (Array.isArray(msg.data.bars)) visualizerBars = msg.data.bars
      if (Array.isArray(msg.data.wave)) visualizerWave = msg.data.wave
    } else if (msg.event === "queue" && msg.data) {
      queue = msg.data
    } else if (msg.event === "offline" && msg.data) {
      applyOffline(msg.data)
    }
  }

  // ---- High-level playback & engine actions ------------------------------
  function wakeIfStopped() {
    if (connected && engine.status === "stopped") startEngine()
  }

  function startEngine(cb) {
    if (!bridge.connected) {
      maybeSpawnDaemon(true)
      if (cb) cb(false, null, "starting")
      return
    }
    rpc("engine.start", {}, cb)
  }

  function stopEngine(cb) { rpc("engine.stop", {}, cb) }

  function restartEngine(cb) {
    if (!bridge.connected) {
      maybeSpawnDaemon(true)
      if (cb) cb(false, null, "starting")
      return
    }
    rpc("engine.restart", {}, cb)
  }

  function transport(action) { rpc("transport", { action: action }) }
  function seek(seconds) {
    const raw = Math.max(0, Number(seconds) || 0)
    const target = duration > 0 ? Math.min(duration, raw) : raw
    _seekHoldPos = target
    _seekHoldVid = player.videoId || ""
    _seekHoldUntil = Date.now() + 1200
    player = Object.assign({}, player, { position: target, atMs: Date.now() })
    livePosition = target
    rpc("seek", { seconds: target })
  }
  function setVolume(level) { rpc("volume", { level: Model.clamp(Math.round(Number(level) || 0), 0, 100) }) }
  function setMuted(m) { rpc("mute", { muted: !!m }) }
  function cycleRepeat() { rpc("repeat", { mode: Model.nextRepeat(repeatMode) }) }
  function toggleShuffle() { rpc("shuffle", {}) }

  function toggleLike() {
    if (!player.videoId) return
    rpc("like", { videoId: player.videoId, status: Model.nextLike(likeStatus) })
  }

  function dislikeCurrent() {
    if (!player.videoId) return
    const next = likeStatus === "DISLIKE" ? "INDIFFERENT" : "DISLIKE"
    rpc("like", { videoId: player.videoId, status: next })
  }

  function playItem(args, cb) { rpc("play", args, cb) }
  function startRadio(args, cb) { rpc("radio", args, cb) }
  function queueAdd(args, cb) { rpc("queue.add", args, cb) }
  function queueMove(fromIdx, toIdx, cb) { rpc("queue.move", { from: fromIdx, to: toIdx }, cb) }
  function queueRemove(idx, automix, cb) { rpc("queue.remove", { index: idx, automix: !!automix }, cb) }
  function queueJump(idx, automix, cb) { rpc("queue.jump", { index: idx, automix: !!automix }, cb) }
  function queueMore(cb) { rpc("queue.more", {}, cb) }
  function refreshQueue(cb) {
    rpc("queue", {}, function(ok, data, err) {
      if (ok && data) root.queue = data
      if (cb) cb(ok, data, err)
    })
  }

  function fetchHome(cb) { rpc("home", {}, cb) }
  function fetchLibrary(section, cb) { rpc("library", { section: section }, cb) }

  // Cached user playlists for instant Command Palette access (cleared on account switch)
  property var cachedPlaylists: []
  property bool playlistsLoading: false
  property double _playlistsFetchedAt: 0

  onAccountKeyChanged: {
    cachedPlaylists = []
    _playlistsFetchedAt = 0
  }

  function adoptPlaylists(data) {
    if (!data || !Array.isArray(data.sections)) return
    const out = []
    const seen = {}
    for (let s = 0; s < data.sections.length; s++) {
      const items = (data.sections[s] && Array.isArray(data.sections[s].items)) ? data.sections[s].items : []
      for (let i = 0; i < items.length; i++) {
        const it = items[i]
        if (!it || !it.title) continue
        const rawPl = it.playlistId ? String(it.playlistId) : ""
        const browseId = it.browseId ? String(it.browseId) : (rawPl ? (rawPl.indexOf("VL") === 0 ? rawPl : ("VL" + rawPl)) : "")
        if (!browseId || seen[browseId]) continue
        seen[browseId] = true
        out.push({
          title: String(it.title),
          subtitle: String(it.subtitle || ""),
          browseId: browseId,
          playlistId: rawPl
        })
      }
    }
    cachedPlaylists = out
    _playlistsFetchedAt = Date.now()
  }

  function ensurePlaylists(force) {
    if (!connected || !engineReady || !signedIn || playlistsLoading) return
    const now = Date.now()
    if (!force && cachedPlaylists.length > 0 && (now - _playlistsFetchedAt) < 120000) return
    playlistsLoading = true
    fetchLibrary("playlists", function(ok, data) {
      root.playlistsLoading = false
      if (ok && data) root.adoptPlaylists(data)
    })
  }
  function fetchBrowse(id, continuation, cb) {
    const args = { id: id }
    if (continuation) args.continuation = continuation
    rpc("browse", args, cb)
  }
  function fetchSearch(q, filter, cb) {
    const args = { q: q }
    if (filter) args.filter = filter
    rpc("search", args, cb)
  }
  function fetchSuggestions(q, cb) { rpc("suggest", { q: q }, cb) }
  function fetchLyrics(videoId, cb) { rpc("lyrics", { videoId: videoId }, cb) }
  function fetchPlaylistOptions(videoId, cb) { rpc("playlist.options", { videoId: videoId }, cb) }
  function addToPlaylist(playlistId, videoId, force, cb) {
    rpc("playlist.add", { playlistId: playlistId, videoId: videoId, force: !!force }, cb)
  }
  function createPlaylist(title, videoIds, cb) {
    const args = { title: title }
    if (videoIds && videoIds.length) args.videoIds = videoIds
    rpc("playlist.create", args, cb)
  }

  function beginSignIn(cb) { rpc("signin.begin", {}, cb) }
  function cancelSignIn(cb) { rpc("signin.cancel", {}, cb) }
  function listAccounts(cb) {
    rpc("account.list", {}, function(ok, data, err) {
      if (ok && data && Array.isArray(data.accounts)) root.channels = data.accounts
      if (cb) cb(ok, data, err)
    })
  }
  function selectAccount(pageId, cb) { rpc("account.select", { pageId: pageId || "" }, cb) }
  function signOut(cb) { rpc("signout", {}, cb) }
  function clearArtCache(cb) { rpc("cache.clear", {}, cb) }
  function eraseProfile(cb) { rpc("profile.erase", {}, cb) }

  function refreshOffline(cb) {
    rpc("offline.status", {}, function(ok, data, err) {
      if (ok && data) root.applyOffline(data)
      if (cb) cb(ok, data, err)
    })
  }

  function pinTrack(trackOrVideoId, cb) {
    let args = {}
    if (typeof trackOrVideoId === "string") {
      args.videoId = trackOrVideoId
    } else if (trackOrVideoId && trackOrVideoId.videoId) {
      args.videoId = String(trackOrVideoId.videoId)
      args.track = trackOrVideoId
    } else {
      if (cb) cb(false, null, "missing videoId")
      return
    }
    rpc("offline.pin", args, function(ok, data, err) {
      if (ok && data) root.applyOffline(data)
      if (cb) cb(ok, data, err)
    })
  }

  function unpinTrack(videoId, cb) {
    if (!videoId) return
    rpc("offline.unpin", { videoId: String(videoId) }, function(ok, data, err) {
      if (ok && data) root.applyOffline(data)
      if (cb) cb(ok, data, err)
    })
  }

  function pinCollection(opts, cb) {
    if (!opts || !opts.collectionId) return
    const args = { collectionId: String(opts.collectionId) }
    if (opts.kind) args.kind = String(opts.kind)
    if (opts.title) args.title = String(opts.title)
    if (opts.subtitle) args.subtitle = String(opts.subtitle)
    if (opts.thumb) args.thumb = String(opts.thumb)
    if (opts.playlistId) args.playlistId = String(opts.playlistId)
    if (Array.isArray(opts.tracks) && opts.tracks.length > 0) args.tracks = opts.tracks
    rpc("offline.pin", args, function(ok, data, err) {
      if (ok && data) root.applyOffline(data)
      if (cb) cb(ok, data, err)
    })
  }

  function unpinCollection(collectionId, cb) {
    if (!collectionId) return
    rpc("offline.unpin", { collectionId: String(collectionId) }, function(ok, data, err) {
      if (ok && data) root.applyOffline(data)
      if (cb) cb(ok, data, err)
    })
  }

  function playOffline(collectionId, videoId, shuffle, cb) {
    const args = { shuffle: !!shuffle }
    if (collectionId) args.collectionId = String(collectionId)
    if (videoId) args.videoId = String(videoId)
    rpc("offline.play", args, cb)
  }

  function clearOfflineCache(cb) {
    rpc("offline.clear", {}, function(ok, data, err) {
      if (ok && data) root.applyOffline(data)
      if (cb) cb(ok, data, err)
    })
  }

  function refreshAccountDetails(cb) {
    rpc("account.info", {}, function(ok, data, err) {
      if (ok && data) root.accountDetails = data
      if (cb) cb(ok, data, err)
    })
  }

  Component.onDestruction: {
    Quickshell.execDetached(["/usr/bin/hyprctl", "eval", Model.KEYS_OFF_LUA])
  }
}
