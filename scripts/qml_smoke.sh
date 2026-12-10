#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
if ! command -v quickshell >/dev/null 2>&1 || [ ! -d /usr/share/omarchy/shell ]; then
  echo "SKIP: quickshell or /usr/share/omarchy/shell not installed"
  exit 0
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/config"
for item in /usr/share/omarchy/shell/*; do
  [[ "$(basename "$item")" == "shell.qml" ]] || ln -s "$item" "$work/config/$(basename "$item")"
done

cat > "$work/config/shell.qml" <<EOF
import QtQuick
import Quickshell
import qs.Commons

ShellRoot {
  id: root

  property var mockSvc: QtObject {
    property var settings: ({
      barStyle: "cover", artwork: "dial", playerSize: "full", visualizer: "spectrum",
      albumColors: true, desktopBlur: false, showWhenIdle: true, compactWheel: false,
      motion: "full", notify: true, startPaused: false, normalizeLoudness: true,
      trimSilence: false, eqEnabled: true, eqLoudness: false, eqPreset: "bass",
      eqBands: "[0,0,0,0,0,0,0,0,0,0]", eqPreamp: 0,
      crossfadeSecs: "6", startVolume: "last", globalKeys: true, offlineMaxMb: "2048"
    })
    property bool engineReady: true
    property string accountKey: "test-acct"
    property bool signedIn: true
    property bool signingIn: false
    property bool premium: true
    property var account: ({ signedIn: true, premium: true, name: "Test User", email: "test@example.com", avatar: "" })
    property var channels: ([
      { name: "Main", handle: "@main", pageId: "1", selected: true },
      { name: "Brand", handle: "@brand", pageId: "2", selected: false }
    ])
    property var audioSinks: ([
      { name: "sink1", label: "Built-in Audio", isDefault: true, chosen: true },
      { name: "sink2", label: "USB DAC", isDefault: false, chosen: false }
    ])
    property var engine: ({ status: "ready", version: "4.0.0", pid: 12345 })
    property var glass: ({ compositor: false })
    property var albumColor: ({ valid: false, vivid: "#7aa2f7", soft: "#7aa2f7" })
    property bool albumColorsEnabled: true
    property string artBaseUrl: ""
    property int offlineTrackCount: 2
    property real offlineTotalBytes: 8500000
    property bool offlineDownloading: false
    property var offline: ({
      tracks: [{ videoId: "abc123", title: "Offline Track", artist: "Artist", duration: "3:20", thumb: "" }],
      collections: [{ id: "liked", kind: "playlist", title: "Liked Songs", cachedCount: 2, totalCount: 2, sizeBytes: 8500000, thumb: "" }],
      trackIds: ["abc123"],
      downloading: false, pendingCount: 0, completedCount: 2, totalQueued: 2,
      totalBytes: 8500000, trackCount: 2, lastError: ""
    })
    property bool hasTrack: true
    property string trackVideoId: "abc123"
    property string trackTitle: "Test Track"
    property string trackArtist: "Test Artist"
    property string trackAlbum: "Test Album"
    property string trackThumb: ""
    property var trackArtists: ([{ name: "Test Artist", browseId: "UC123" }])
    property var trackAlbumObj: ({ name: "Test Album", browseId: "MPRE123" })
    property bool playing: false
    property bool buffering: false
    property bool engineStarting: false
    property bool offlinePlaying: false
    property string qualityText: "Opus 160k"
    property real duration: 200
    property real livePosition: 45
    property int volume: 80
    property bool muted: false
    property string repeatMode: "NONE"
    property bool shuffled: false
    property string likeStatus: "LIKE"
    property string audioItag: "251"
    property bool canNext: true
    property bool canPrev: true
    property int sleepRemaining: 0
    property int sleepMinutes: 0
    property bool sleepEndOfTrack: false
    property bool playlistsLoading: false
    property int positionObservers: 0
    property int visualizerObservers: 0
    property var visBars: ([0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0])
    property var visWave: ([0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0])
    property real visEnergy: 0
    property var queue: ({
      items: [
        { videoId: "abc123", title: "Current Track", artist: "Artist", duration: "3:20", thumb: "" },
        { videoId: "def456", title: "Next Track", artist: "Artist 2", duration: "4:05", thumb: "" }
      ],
      automix: [], index: 0, more: false, version: 1
    })
    property var history: ([{ videoId: "abc123", title: "Test Track", artist: "Test Artist", duration: "3:20", thumb: "" }])
    property var cachedPlaylists: ([])
    property var player: ({ videoId: "abc123", title: "Test Track", artist: "Test Artist", duration: 200, position: 45, playing: false })
    property int rpcCount: 0

    function setting(k, d) { return (k in settings) ? settings[k] : d }
    function settingBool(k, d) { var v = setting(k, d); return v === true || String(v) === "true" }
    function settingStr(k, d) { return String(setting(k, d)) }
    function saveSetting(k, v) {}
    function applyEqPreset(p) {}
    function moveAudioToSink(s) {}
    function rpc(m, a, cb) {
      rpcCount++
      if (cb) cb(true, { sections: [], items: [], tracks: [], playlists: [], kind: "plain", text: "Line 1\nLine 2" })
    }
    function offlineRpc(m, a, cb) { if (cb) cb(true, offline) }
    function fetchLibrary(s, cb) { rpcCount++; if (cb) cb(true, { sections: [], items: [], tracks: [] }) }
    function fetchBrowse(id, cont, cb) { rpcCount++; if (cb) cb(true, { title: "Album", tracks: [], sections: [] }) }
    function adoptPlaylists(d) {}
    function refreshQueue(cb) { rpcCount++; if (cb) cb(true, queue) }
    function refreshOffline(cb) { if (cb) cb(true, offline) }
    function isTrackOffline(id) { return id === "abc123" }
    function isCollectionPinned(id) { return id === "liked" }
    function offlineCollection(id) { return offline.collections[0] }
    function transport(a) {}
    function seek(t) {}
    function setVolume(v) {}
    function toggleLike() {}
    function toggleMute() {}
    function cycleRepeat() {}
    function toggleShuffle() {}
    function queueAdd(it, where) {}
    function startRadio(it) {}
    function playItem(args) {}
    function playFromQueue(i) {}
    function removeFromQueue(i) {}
    function moveInQueue(a, b) {}
    function pinTrack(t, cb) {}
    function unpinTrack(id, cb) {}
    function pinCollection(o, cb) {}
    function unpinCollection(id, cb) {}
    function playOffline(c, v, s, cb) {}
    function ensurePlaylistsLoaded(cb) { if (cb) cb(true, []) }
    function ensurePlaylists(force) {}
    function wakeIfStopped() {}
    function registerBarWidget(w) {}
    function unregisterBarWidget(w) {}
  }

  FloatingWindow {
    id: win
    implicitWidth: 720
    implicitHeight: 560
    color: "#1a1b26"
    Item { id: host; anchors.fill: parent }
  }

  property var targets: [
    "views/SettingsView.qml",
    "views/HomeSearchView.qml",
    "views/LibraryView.qml",
    "views/QueueView.qml",
    "views/LyricsView.qml",
    "views/HistoryView.qml",
    "views/DetailView.qml",
    "views/SaveListDialog.qml",
    "views/RowList.qml",
    "ui/CommandPalette.qml",
    "ui/HintOverlay.qml",
    "ui/TextField.qml",
    "ui/RoundedArt.qml",
    "player/Drawers.qml",
    "player/AudioVisualizer.qml",
    "player/CoverFlow.qml",
    "player/CdWheel.qml",
    "player/TransportControls.qml"
  ]
  property int idx: 0
  property var currentObj: null
  property int failures: 0

  Timer {
    interval: 40
    repeat: true
    running: true
    onTriggered: {
      if (root.currentObj) { root.currentObj.destroy(); root.currentObj = null }
      if (root.idx >= root.targets.length) {
        console.log("QML_SMOKE_DONE failures=" + root.failures)
        Qt.quit()
        return
      }
      var rel = root.targets[root.idx++]
      var comp = Qt.createComponent("file://$ROOT/" + rel)
      if (comp.status !== Component.Ready) {
        console.log("QML_SMOKE_ERROR " + rel + ": " + comp.errorString())
        root.failures++
        return
      }
      var props = { width: 680, height: 480 }
      var beforeRpc = root.mockSvc.rpcCount
      var obj = comp.createObject(host, props)
      if (!obj) {
        console.log("QML_SMOKE_ERROR " + rel + ": createObject failed: " + comp.errorString())
        root.failures++
        return
      }
      if ("svc" in obj) obj.svc = root.mockSvc
      if ("active" in obj) obj.active = true

      // Exercise key interactive paths so regressions in sub-sections/methods fail immediately.
      if (rel === "views/SettingsView.qml") {
        var secs = ["account", "appearance", "sound", "engine"]
        for (var s = 0; s < secs.length; s++) obj.section = secs[s]
      } else if (rel === "views/LibraryView.qml") {
        obj.loadSection("offline", false)
        if (!obj.computedRows || obj.computedRows.length < 3) {
          console.log("QML_SMOKE_ERROR LibraryView offline rows missing")
          root.failures++
        }
      } else if (rel === "views/QueueView.qml") {
        obj.removeSelectedFromQueue()
      } else if (rel === "ui/CommandPalette.qml") {
        obj.openPalette()
        if (!obj.filteredCommands || obj.filteredCommands.length < 10) {
          console.log("QML_SMOKE_ERROR CommandPalette filteredCommands empty after openPalette()")
          root.failures++
        }
        obj.moveSelection(1)
        if (obj.selectedIndex !== 1) {
          console.log("QML_SMOKE_ERROR CommandPalette moveSelection failed")
          root.failures++
        }
      } else if (rel === "views/HomeSearchView.qml" || rel === "views/HistoryView.qml" || rel === "views/LyricsView.qml") {
        if (root.mockSvc.rpcCount <= beforeRpc) {
          console.log("QML_SMOKE_ERROR " + rel + " did not trigger initial load when activated")
          root.failures++
        }
      }
      root.currentObj = obj
    }
  }
}
EOF

QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software QT_QPA_PLATFORMTHEME= QT_STYLE_OVERRIDE= \
  timeout 25 quickshell -p "$work/config" --no-color >"$work/log" 2>&1 || true

if ! grep -q "QML_SMOKE_DONE failures=0" "$work/log"; then
  echo "QML runtime smoke test failed:" >&2
  cat "$work/log" >&2
  exit 1
fi

SCENE_WARNS=$(grep -E "WARN scene:|QML_SMOKE_ERROR|TypeError|ReferenceError|Unable to assign" "$work/log" || true)
if [ -n "$SCENE_WARNS" ]; then
  echo "QML runtime warnings detected:" >&2
  echo "$SCENE_WARNS" >&2
  exit 1
fi

echo "QML runtime smoke passed (18 views/components, 0 warnings)"
