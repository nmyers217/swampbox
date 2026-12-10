import QtQuick
import Quickshell
import Quickshell.Hyprland
import Quickshell.Io
import Quickshell.Services.Pipewire
import qs.Commons
import "lib/Model.js" as Model
import "lib" as Lib
import "ui" as UI

// Singleton shell service for ogremagi.swampbox.
// Talks JSON-lines over Unix socket to the detached static C11 `swampbox daemon`,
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
  property var _barWidgets: []

  function registerBarWidget(w) {
    if (!w) return
    const next = _barWidgets.filter(function(item) { return item && item !== w })
    next.push(w)
    _barWidgets = next
  }

  function unregisterBarWidget(w) {
    if (!w) return
    _barWidgets = _barWidgets.filter(function(item) { return item && item !== w })
  }

  function _dispatchIpc(action) {
    const live = _barWidgets.filter(function(w) { return !!w })
    _barWidgets = live
    if (live.length === 0) return

    let anyOpen = false
    for (let i = 0; i < live.length; i++) {
      if (live[i].openSurface !== "none") anyOpen = true
    }
    if (action === "close" || (action === "toggle" && anyOpen)) {
      for (let j = 0; j < live.length; j++) live[j].close()
      return
    }

    const focusedName = Hyprland.focusedMonitor ? String(Hyprland.focusedMonitor.name) : ""
    let target = null
    if (focusedName) {
      for (let k = live.length - 1; k >= 0; k--) {
        if (live[k].screenName === focusedName) { target = live[k]; break }
      }
    }
    if (!target) target = live[live.length - 1]
    for (let m = 0; m < live.length; m++) {
      if (live[m] !== target && live[m].openSurface !== "none") live[m].close()
    }
    if (action === "library") target.openLibrary("library")
    else target.openMini()
  }

  // Single plugin-wide CLI IPC target (avoids duplicate-handler collisions across monitors):
  // `omarchy-shell ogremagi.swampbox toggle|open|close|library`
  IpcHandler {
    target: "ogremagi.swampbox"
    function toggle() { root._dispatchIpc("toggle") }
    function open() { root._dispatchIpc("open") }
    function close() { root._dispatchIpc("close") }
    function library() { root._dispatchIpc("library") }
  }

  function setting(name, fallback) {
    const val = settings ? settings[name] : undefined
    return (val === undefined || val === null) ? fallback : val
  }

  function settingBool(name, fallback) {
    const v = setting(name, fallback)
    return v === true || String(v) === "true"
  }

  function settingStr(name, fallback) {
    return String(setting(name, fallback))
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
    settings = next
    if (shell && typeof shell.updateEntryInline === "function") {
      shell.updateEntryInline(pluginId, next)
    }
    syncDaemonConfig()
  }

  function adoptSettings(incoming) {
    if (!incoming) return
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
  property var channels: []
  property var player: ({})
  property var queue: ({ items: [], automix: [], index: -1, more: false, version: 0 })
  property var offline: ({})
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
  property real _pendingSeekTarget: -1
  property double _lastSeekSentMs: 0

  Timer {
    id: seekCoalesceTimer
    interval: 50
    repeat: false
    onTriggered: {
      if (root._pendingSeekTarget >= 0) {
        const target = root._pendingSeekTarget
        root._pendingSeekTarget = -1
        root._lastSeekSentMs = Date.now()
        root.rpc("seek", { seconds: target })
      }
    }
  }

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
  readonly property bool albumColorsEnabled: settingBool("albumColors", true)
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
      const isDef = nm === defName
      out.push({
        name: nm,
        label: label,
        isDefault: isDef,
        chosen: (selectedSink && selectedSink === nm) || (!selectedSink && isDef)
      })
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
    if (!settingBool("notify", true)) return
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
  readonly property bool wantGlobalKeys: settingBool("globalKeys", true)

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
  property bool _daemonUpgradeRequested: false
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
      "i=0; while [ \"$i\" -lt 20 ] && [ \"$(systemctl --user is-active ogremagi-swampbox-engine 2>/dev/null || true)\" = \"deactivating\" ]; do sleep 0.1; i=$((i+1)); done; systemctl --user reset-failed ogremagi-swampbox-engine >/dev/null 2>&1 || true; exec systemd-run --user --unit=ogremagi-swampbox-engine --collect --quiet \"$1\" daemon",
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
      const engVer = data.engine && data.engine.version ? String(data.engine.version).replace(/-native$/, "") : ""
      if (engVer && engVer !== Model.CODE_VERSION && !root._daemonUpgradeRequested) {
        root._daemonUpgradeRequested = true
        root._daemonSpawnAttempted = true
        root.startingDaemon = true
        spawnCooldownTimer.restart()
        rpc("bridge.quit", {})
        Quickshell.execDetached([
          "/usr/bin/bash",
          "-lc",
          "systemctl --user stop ogremagi-swampbox-engine >/dev/null 2>&1 || true; systemctl --user reset-failed ogremagi-swampbox-engine >/dev/null 2>&1 || true; exec systemd-run --user --unit=ogremagi-swampbox-engine --collect --quiet \"$1\" daemon",
          "swampbox-upgrade",
          root.binPath
        ])
        return
      }
      if (data.artBaseUrl) root.artBaseUrl = String(data.artBaseUrl)
      if (data.engine) root.engine = data.engine
      if (data.account) root.account = data.account
      if (data.channels) root.channels = data.channels
      if (data.player) root.player = data.player
      if (data.queue) root.queue = data.queue
      if (data.offline) root.applyOffline(data.offline)
      root.syncDaemonConfig()
      root.syncVisualizerSubscription()

      if (root.engine.status === "stopped" && root.settingBool("autostart", false)) {
        root.startEngine()
      } else if (root.engineReady && root.signedIn && !root.account.name) {
        root.refreshAccountDetails()
      }
    })
  }

  function syncDaemonConfig() {
    if (!connected) return
    const xfadeParsed = Number(setting("crossfadeSecs", 0))
    const offlineMaxParsed = Number(setting("offlineMaxMb", 2048))
    rpc("start.set", {
      startPaused: settingBool("startPaused", false),
      startVolume: settingStr("startVolume", "last"),
      normalizeLoudness: settingBool("normalizeLoudness", true),
      crossfadeSecs: isNaN(xfadeParsed) ? 0 : Math.max(0, Math.min(12, Math.round(xfadeParsed))),
      trimSilence: settingBool("trimSilence", false),
      offlineMaxMb: isNaN(offlineMaxParsed) ? 2048 : Math.max(0, Math.round(offlineMaxParsed))
    })
    applySavedEq()
  }

  function applySavedEq() {
    if (!connected || !engineReady) return
    rpc("eq.set", {
      enabled: settingBool("eqEnabled", false),
      bands: Model.parseEqBands(setting("eqBands", "[0,0,0,0,0,0,0,0,0,0]")),
      preamp: Number(setting("eqPreamp", 0)) || 0,
      loudness: settingBool("eqLoudness", false)
    })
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
    } else if (msg.event === "channels" && msg.data) {
      channels = Array.isArray(msg.data) ? msg.data : []
    } else if (msg.event === "player" && msg.data) {
      const prevVid = player.videoId
      let incoming = msg.data
      if (_seekHoldUntil > 0 && (seekCoalesceTimer.running || Date.now() < _seekHoldUntil) && incoming.videoId === _seekHoldVid) {
        const incPos = Number(incoming.position) || 0
        if (!seekCoalesceTimer.running && Math.abs(incPos - _seekHoldPos) <= 2.5) {
          _seekHoldUntil = 0
        } else {
          incoming = Object.assign({}, incoming, { position: _seekHoldPos, atMs: Date.now() })
        }
      } else if (_seekHoldUntil > 0 && !seekCoalesceTimer.running) {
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
      glassBlur.refresh()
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

  function engineRpc(op, cb) {
    if (!bridge.connected) {
      maybeSpawnDaemon(true)
      if (cb) cb(false, null, "starting")
      return
    }
    rpc(op, {}, cb)
  }

  function startEngine(cb) { engineRpc("engine.start", cb) }
  function stopEngine(cb) { rpc("engine.stop", {}, cb) }
  function restartEngine(cb) { engineRpc("engine.restart", cb) }

  function transport(action) { rpc("transport", { action: action }) }
  function seek(seconds) {
    const raw = Math.max(0, Number(seconds) || 0)
    const target = duration > 0 ? Math.min(duration, raw) : raw
    const now = Date.now()
    _seekHoldPos = target
    _seekHoldVid = player.videoId || ""
    _seekHoldUntil = now + 1500
    player = Object.assign({}, player, { position: target, atMs: now })
    livePosition = target
    if (!seekCoalesceTimer.running && (now - _lastSeekSentMs) >= 60) {
      _pendingSeekTarget = -1
      _lastSeekSentMs = now
      rpc("seek", { seconds: target })
    } else {
      _pendingSeekTarget = target
      seekCoalesceTimer.restart()
    }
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
  function refreshQueue(cb) {
    rpc("queue", {}, function(ok, data, err) {
      if (ok && data) root.queue = data
      if (cb) cb(ok, data, err)
    })
  }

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

  function beginSignIn(cb) { rpc("signin.begin", {}, cb) }
  function listAccounts(cb) {
    rpc("account.list", {}, function(ok, data, err) {
      if (ok && data && Array.isArray(data.accounts)) root.channels = data.accounts
      if (cb) cb(ok, data, err)
    })
  }
  function clearArtCache(cb) { rpc("cache.clear", {}, cb) }

  function offlineRpc(op, args, cb) {
    rpc(op, args || {}, function(ok, data, err) {
      if (ok && data) root.applyOffline(data)
      if (cb) cb(ok, data, err)
    })
  }

  function refreshOffline(cb) { offlineRpc("offline.status", {}, cb) }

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
    offlineRpc("offline.pin", args, cb)
  }

  function unpinTrack(videoId, cb) {
    if (!videoId) return
    offlineRpc("offline.unpin", { videoId: String(videoId) }, cb)
  }

  function pinCollection(opts, cb) {
    if (!opts || !opts.collectionId) return
    const args = { collectionId: String(opts.collectionId) }
    const strKeys = ["kind", "title", "subtitle", "thumb", "playlistId"]
    for (let i = 0; i < strKeys.length; i++) {
      if (opts[strKeys[i]]) args[strKeys[i]] = String(opts[strKeys[i]])
    }
    if (Array.isArray(opts.tracks) && opts.tracks.length > 0) args.tracks = opts.tracks
    offlineRpc("offline.pin", args, cb)
  }

  function unpinCollection(collectionId, cb) {
    if (!collectionId) return
    offlineRpc("offline.unpin", { collectionId: String(collectionId) }, cb)
  }

  function playOffline(collectionId, videoId, shuffle, cb) {
    const args = { shuffle: !!shuffle }
    if (collectionId) args.collectionId = String(collectionId)
    if (videoId) args.videoId = String(videoId)
    rpc("offline.play", args, cb)
  }

  function refreshAccountDetails(cb) {
    rpc("account.info", {}, function(ok, data, err) {
      if (ok && data) root.account = Object.assign({}, root.account, data)
      if (cb) cb(ok, data, err)
    })
  }

  Component.onDestruction: {
    Quickshell.execDetached(["/usr/bin/hyprctl", "eval", Model.KEYS_OFF_LUA])
  }
}
