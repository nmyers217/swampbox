# 🎵 Swampbox

Fixing everything wrong with YouTube Music on the desktop of the future — native, lightweight, and built right into your [Omarchy](https://omarchy.org) bar. The most delightful, lightweight way to use YouTube Music — even better than opening it in a browser tab.

> ✨ **Swampbox v4.0:** *Now with 50% less memory — and 100% of the music.*

<p align="center">
  <img src="docs/desktop-preview.jpg" alt="Swampbox on the Omarchy desktop" width="100%" />
</p>

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/player-closeup.jpg" alt="Swampbox mini-player with CD wheel and live liquid waveform visualizer" width="100%" />
    </td>
    <td align="center" width="50%">
      <img src="docs/visualizer-spectrum.jpg" alt="Swampbox mini-player with Cover Flow and live spectrum visualizer" width="100%" />
    </td>
  </tr>
</table>

---

## ✨ What it does

Most desktop YouTube Music players wrap a full web browser in the background, quietly eating half a gigabyte of memory all day. Swampbox runs natively instead — using roughly **11 MB of memory** while idle and **~15 MB** while playing — so you can leave your music running all day without noticing it's there, while getting a faster, richer experience than YouTube Music in a browser tab.

- 🎛️ **Right in your bar:** Album art with a live progress ring, quick play/pause/skip buttons, hover preview, scroll for volume, and `Shift + scroll` to scrub through a song.
- 💿 **A clean mini-player:** Switch between Full, Compact, and Small layouts, cycle between a spinning CD wheel, Cover Flow, and a full-size **live audio visualizer**, and pull open quick drawers for a **10-band equalizer**, **sleep timer** (with gentle fade-out), **audio output switcher**, and **Up Next queue**.
- 🌊 **Live audio visualizer:** Real-time **Spectrum**, **Waveform**, and **Radial Halo** modes that react to your music — glowing softly behind the frosted-glass player or taking center stage in Showcase mode, using zero CPU when paused or closed.
- 🎶 **Gapless, crossfade & balanced sound:** Seamless transitions between tracks and instant skips, optional smooth **crossfade** (2–12 s) and **silence trimming** in Settings, automatic volume leveling across loud and quiet tracks, and automatic recovery after long pauses.
- 📚 **Full library & lyrics:** Browse Home, Liked Songs, Playlists, Albums, Artists, History, and live Search with synced lyrics and save-to-playlist support.
- 💾 **Offline listening:** Download Liked Songs, playlists, albums, or individual tracks for offline playback, with configurable storage limits and a dedicated **Library → Offline** tab.
- ⌨️ **Keyboard-first control:** Full `Tab` and arrow-key navigation across every control, a fuzzy-search **Command Palette** (`Ctrl + K` or `:`) for playlists, settings, outputs, and actions, plus Vimium-style **Hint Mode** (`f` or `Ctrl + J`) to jump anywhere in one or two keystrokes.
- 🎧 **Picks up where you left off:** Remembers your song, queue, timestamp, volume, and equalizer settings across restarts. Works naturally with media keys, Bluetooth headphones, and YouTube Brand Accounts / channels.

---

## ⚡ As of Swampbox v4.0

| | Typical Browser / Electron Player | **Swampbox v4.0** |
| :--- | :---: | :---: |
| **Memory (idle / playing)** | ~500–730 MB | **~11 MB** *(~15 MB playing)* |
| **App size** | ~150+ MB | **4.8 MB** *(single native binary)* |
| **Background threads** | 30+ | **4** *(5 playing)* |
| **Track start** | ~1–2 s | **~200–300 ms** *(instant offline)* |
| **Extra runtime required** | Chromium / Electron | **None** *(native Linux app)* |

Want the full performance story, engineering details, and project philosophy? Check out [CHANGELOG.md](CHANGELOG.md).

---

## 🚀 Install

### What you need
- 🖥️ **Omarchy 4.5+** (PipeWire and Opus are already included)
- 🌐 **A Chromium-based browser** (`chromium`, `brave`, `chrome`, or `vivaldi`) — only opened once when you sign in to Google, then closed immediately
- 🦀 **Rust (`cargo`)** *(optional on `x86_64`)* — Swampbox automatically downloads a verified prebuilt binary from GitHub Releases and only falls back to building from source if needed

### Install in two commands

```bash
omarchy plugin install https://github.com/nmyers217/swampbox --enable
omarchy restart shell
```

Once it's in your bar, click the Swampbox icon (or press `Super + Alt + M`) and click **Sign in**. If you keep your music on a YouTube Brand Account or sub-channel, open **Settings → Account** and pick your channel from the list.

### 🔄 Update

```bash
omarchy plugin update ogremagi.swampbox
omarchy restart shell
```

### 🧹 Uninstall

To stop the background service, remove all saved session/cache files, and uninstall the plugin:

```bash
~/.config/omarchy/plugins/ogremagi.swampbox/bin/swampbox uninstall
omarchy plugin remove ogremagi.swampbox
omarchy restart shell
```

---

## ⌨️ Controls & Shortcuts

### Bar gestures
| Gesture | Action |
| :--- | :--- |
| **Left-click cover** | Open or close the mini-player |
| **Middle-click** | Play / Pause |
| **Right-click** | Next track |
| **Scroll** | Volume ±5% |
| **Shift + Scroll** | Seek ±10s |

### Global shortcuts *(can be toggled in Settings)*
| Shortcut | Action |
| :--- | :--- |
| `Super + Alt + M` | Toggle player |
| `Super + Alt + P` | Play / Pause |
| `Super + Alt + N` | Next track |
| `Super + Alt + B` | Previous track |
| `Super + Alt + L` | Like / unlike current song |

### In-app keyboard navigation *(Mini-Player, Drawers & Library Panel)*
| Key | Action |
| :--- | :--- |
| `Tab` / `Shift + Tab` | Move focus across buttons, toggles, sliders, drawers, and dialogs |
| `Enter` / `Space` | Activate focused control or play/open highlighted item *(or Play/Pause)* |
| `↑` `↓` `←` `→` *(or `j` / `k`)* | Navigate lists, shelves, grids, lyrics, and sliders *(or seek/volume in Mini-Player)* |
| `/` or `Ctrl + F` | Jump to search |
| `:` or `Ctrl + K` | Open Command Palette (search tabs, playlists, EQ, outputs, sleep timer & actions) |
| `f` or `Ctrl + J` | Toggle Hint Mode (quick-jump keycap badges) |
| `1`–`6` | Switch Library tabs (`Home`, `Library`, `Queue`, `Lyrics`, `History`, `Settings`) |
| `Ctrl + ↑` / `↓` · `Delete` | Reorder / remove highlighted track in Queue |
| `Backspace` / `Esc` | Go back / close dialog, drawer, or popup |

---

## 🔧 Under the Hood

For anyone curious about how it's built or looking to contribute:

### 🏗️ Architecture

```text
BarWidget.qml / MiniPlayer / LibraryPanel  (Omarchy Quickshell QML)
        │
   Service.qml  ──(Unix socket 0600, JSON-lines)──▶  swampbox daemon (Rust / current_thread tokio)
        │                                                ├── Shared HTTP/TLS client (rustls + native roots)
        │                                                ├── InnerTube API client (WEB_REMIX + ANDROID_MUSIC)
        │                                                ├── Stream resolver + idle-exiting yt-dlp/ejs QuickJS worker
        │                                                ├── Audio: HTTP range / local offline ─▶ symphonia + libopus
        │                                                │     └─▶ Lock-free ring ─▶ 10-band biquad EQ ─▶ PipeWire RT (+ visualizer tap)
        ├── Quickshell.Services.Pipewire (sinks)         ├── Native MPRIS2 via sd-bus (libsystemd)
        └── notify-send (cached local art)               ├── Loopback LRU artwork cache & offline audio store (~/.cache/ogremagi.swampbox/)
                                                         └── Session & playback state (0600 JSON, background cookie rotation)
```

- 🔊 **Audio pipeline:** Streams HTTP byte-range chunks into `symphonia` + `libopus`, pre-buffers the next track early for sample-accurate gapless handoff, and feeds a lock-free ring buffer into a real-time `libpipewire-0.3` playback node with pure-Rust EQ, loudness normalization, crossfade, and silence trimming.
- 🧩 **Stream solving:** Bundles official Unlicense `yt-dlp/ejs` inside an embedded QuickJS (`rquickjs`) worker thread that runs only when resolving a track URL and exits after 30 seconds idle (zero Node.js or Python dependency).
- 🔒 **Privacy & local files:** Session cookies and playback state are stored `0600` under `~/.local/share/ogremagi.swampbox/`. Caches live in `~/.cache/ogremagi.swampbox/`, and the RPC socket (`0600`) lives in `/run/user/$UID/ogremagi.swampbox/bridge.sock`. The artwork proxy binds strictly to `127.0.0.1` and allowlists YouTube/Google HTTPS image hosts. Zero telemetry.

### 💻 CLI

The launcher at `~/.config/omarchy/plugins/ogremagi.swampbox/bin/swampbox` also works as a CLI:

```bash
swampbox status              # engine status, account, current track
swampbox toggle|open|close   # toggle the shell panel
swampbox play-pause|next|prev|like
swampbox volume 50|+5|-5     # set or adjust volume
swampbox audio-move <sink>   # move PipeWire stream to a sink
swampbox offline status|pin-current|pin-liked|play|clear  # manage offline cache
swampbox call <op> [json]    # send any JSON-RPC op to the daemon
swampbox events              # stream live push events
swampbox quit                # stop the daemon cleanly
swampbox uninstall           # stop daemon & remove all local data/caches
```

### 📁 Repository layout & checks
- `crates/swampbox-core` — shared models (`Track`, `EqConfig`, `StartConfig`), RPC parser, XDG paths
- `crates/swampbox-daemon` — native audio player (`player/`, `pw_shim.c`), `sd-bus` MPRIS2 (`mpris.rs`, `mpris_shim.c`), playback engine (`engine/`), offline store (`offline.rs`), InnerTube client & parsers (`parse.rs`), bundled `yt-dlp/ejs`, auth, art proxy, Unix socket server
- `crates/swampbox-cli` — unified `swampbox` daemon + CLI binary
- `manifest.json`, `Service.qml`, `BarWidget.qml`, `ui/`, `player/`, `panel/`, `views/`, `theme/`, `lib/`, `i18n/` — Omarchy 4.5+ QML plugin
- `bin/swampbox` — launcher wrapper (verified prebuilt `x86_64` releases with `cargo build` fallback; set `SWAMPBOX_FORCE_BUILD=1` to always build locally)
- `scripts/check.sh` & `scripts/bench.sh` — full validation suite and live footprint benchmark

```bash
./scripts/check.sh
```

See [CHANGELOG.md](CHANGELOG.md) for release notes and [ROADMAP.md](ROADMAP.md) for what's next.

---

## 📄 License

[MIT](LICENSE)
