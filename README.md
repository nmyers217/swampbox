# 🎵 Swampbox

Fixing everything wrong with YouTube Music on the desktop of the future — native, lightweight, and built right into your [Omarchy](https://omarchy.org) bar.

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

Most third-party Youtube Music desktop music players wrap a full web browser in the background, quietly eating half a gigabyte of memory all day. Swampbox runs natively instead — using about **10 MB of memory (`6.1 MB PSS`)** idle and **~15 MB (`9.0 MB PSS`)** while actively streaming — so you can leave your music running without noticing it's there.

- 🎛️ **Right in your bar:** Album art with a live progress ring, quick play/pause/skip buttons, hover preview, scroll for volume, and `Shift + scroll` to scrub through a song.
- 💿 **A clean mini-player:** Switch between Full, Compact, and Small layouts, cycle between a spinning CD wheel, Cover Flow, and a dedicated **live audio visualizer** showcase, and pull open quick drawers for a **10-band equalizer**, **sleep timer** (with gentle fade-out), **audio output switcher**, and **Up Next queue**.
- 🌊 **Live audio visualizer:** Real-time **Spectrum**, **Waveform**, and **Radial Halo** modes fed directly from the PipeWire audio tap (on-demand 30 Hz FFT with 60 fps interpolation, zero CPU/IPC when closed or paused) — integrated seamlessly behind the frosted-glass card across every size and view, or as a full-height showcase.
- 🎶 **Gapless, crossfade & balanced sound:** Pre-resolves and buffers the next track early for seamless gapless transitions and instant skips, with optional **equal-power track crossfade** (2–12 s) and **leading/trailing silence trimming** in Settings, per-track `-14 LUFS` loudness normalization (`loudnessDb`), and automatic healing of expired stream URLs after long pauses.
- 📚 **Full library & lyrics:** Browse Home, Liked Songs, Playlists, Albums, Artists, History, and live Search with synced lyrics and save-to-playlist support.
- 💾 **Offline track caching:** Pin Liked Songs, playlists, albums, or individual tracks locally for zero-network playback (with automatic artwork warming, reference-counted cleanup, configurable storage limits, and a dedicated **Library → Offline** tab).
- ⌨️ **Keyboard-first control:** Full `Tab` / arrow-key navigation across every control, a fuzzy-search **Command Palette** (`Ctrl + K` or `:`) for tabs, playlists, EQ presets, PipeWire outputs, sleep timer, visualizer modes, offline actions, and playback controls, plus Vimium-style **Hint Mode** (`f` or `Ctrl + J`) with prefix-free home-row badges and a contextual shortcut strip.
- 🎧 **Picks up where you left off:** Remembers your song, queue, timestamp, volume, and equalizer settings across restarts. Works naturally with media keys, Bluetooth headphones, and YouTube Brand Accounts / channels.

---

## 🚀 Install

### What you need
- 🖥️ **Omarchy 4.5+** (PipeWire and Opus are already included)
- 🌐 **A Chromium-based browser** (`chromium`, `brave`, `chrome`, or `vivaldi`) — only opened once when you sign in to Google, then closed immediately
- 🦀 **Rust (`cargo`)** *(optional on `x86_64`)* — `bin/swampbox` downloads the matching prebuilt binary from GitHub Releases automatically, falling back to `cargo build` only if no matching release is available (`mise use -g rust@stable`, `rustup`, or `pacman -S rust`)

### Install in two commands

```bash
omarchy plugin install https://github.com/nmyers217/swampbox --enable
omarchy restart shell
```

The first time Swampbox starts, it automatically downloads the matching prebuilt `x86_64` binary from GitHub Releases (verifying both source hash and `SHA256SUMS`, or falling back to a local `cargo build` if unavailable) and saves it outside the plugin folder so future updates stay clean. Set `SWAMPBOX_FORCE_BUILD=1` to always build locally from source.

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
| `Tab` / `Shift + Tab` | Move focus across all buttons, toggles, sliders, drawers, and dialogs |
| `Enter` / `Space` | Activate focused control, toggle switch, or play/open highlighted item *(or Play/Pause when no control is focused)* |
| `↑` `↓` `←` `→` *(or `j` / `k`)* | Navigate lists, Home shelves, Library grids, Lyrics, and adjust focused sliders/EQ bands *(or seek/volume in Mini-Player)* |
| `/` or `Ctrl + F` | Jump to search |
| `:` or `Ctrl + K` | Open Command Palette (fuzzy-search tabs, playlists, EQ, outputs, sleep timer, visualizer & actions) |
| `f` or `Ctrl + J` | Toggle Hint Mode (prefix-free home-row jump badges + contextual shortcut strip) |
| `1`–`6` | Switch Library tabs (`Home`, `Library`, `Queue`, `Lyrics`, `History`, `Settings`) |
| `Ctrl + ↑` / `↓` · `Delete` | Reorder / remove highlighted track in Queue |
| `Backspace` / `Esc` | Go back / close dialog, drawer, or popup |

---

## 🔧 Under the Hood

For anyone curious about how it's built or looking to hack on it:

### ⚡ Footprint & v4.0 Performance
Measured live on Arch / Omarchy (`scripts/bench.sh`, signed in with a track loaded & MPRIS2 active):

| Metric | Browser / Electron wrapper | Swampbox v3.4.0 | **Swampbox v4.0** | v3.4 → v4.0 |
| :--- | :--- | :--- | :--- | :--- |
| **Live Daemon RSS (idle / streaming)** | ~500–730 MB | 19.22 MB | **10.68 MB** *(15.16 MB playing)* | **-44.4%** |
| **Live Daemon PSS (idle / streaming)** | ~450–650 MB | 13.44 MB | **6.39 MB** *(8.96 MB playing)* | **-52.5%** |
| **PrivateDirty Heap** | ~400+ MB | 7.30 MB | **3.08 MB** *(4.75 MB playing)* | **-57.8%** |
| **Threads / Open FDs** | 30+ / 200+ | 7 / 36 | **4 / 17** *(5 threads playing)* | **-3 threads · -53% FDs** |
| **Release Binary** | ~150+ MB | 6.53 MB | **4.77 MB** *(with embedded QuickJS)* | **-27.0% (-1.76 MB)** |
| **Cargo Packages** | — | 237 crates | **170 crates** | **-67 crates (-28.3%)** |
| **First-Party LOC** | — | 23,509 | **21,058** *(11,572 Rust · 529 C · 8,957 QML/JS; 20,064 excl. tests)* | **-2,451 LOC (-10.4%)** |
| **Shared libs (`ldd`)** | 200+ | 7 | **7** (`libpipewire-0.3`, `libopus`, `libsystemd`, `libc`, `libm`, `libgcc_s`, `ld-linux`) | +`libsystemd.so.0` (drops `zbus`) |
| **Track start** | ~1–2 s | ~200–300 ms | **~200–300 ms** *(instant offline)* | — |

### 🏗️ Architecture

```text
BarWidget.qml / MiniPlayer / LibraryPanel  (Omarchy Quickshell QML)
        │
   Service.qml  ──(Unix socket 0600, JSON-lines)──▶  swampbox daemon (Rust / current_thread tokio)
        │                                                ├── Single shared HTTP/TLS client (rustls + native roots)
        │                                                ├── InnerTube API client (WEB_REMIX + ANDROID_MUSIC)
        │                                                ├── Stream resolver + idle-exiting yt-dlp/ejs QuickJS worker
        │                                                ├── Audio: HTTP range / local offline ─▶ symphonia + libopus
        │                                                │     └─▶ Lock-free ring ─▶ 10-band biquad EQ ─▶ PipeWire RT (+ PCM visualizer tap)
        ├── Quickshell.Services.Pipewire (sinks)         ├── Zero-thread native MPRIS2 via sd-bus (libsystemd)
        └── notify-send (cached local art)               ├── Loopback LRU artwork cache & offline audio store (~/.cache/ogremagi.swampbox/)
                                                         └── Session & playback state (0600 JSON, background cookie rotation)
```

- 🔊 **Audio pipeline:** Streams 256 KB HTTP byte-range chunks (`reqwest`) into `symphonia` (`mkv`, `isomp4`, `aac`) and `libopus`, pre-buffers the next track ~15 s before track end for sample-accurate gapless ring handoff, and feeds a 256 KB lock-free SPSC ring buffer into a real-time `libpipewire-0.3` playback node (`Swampbox`, `media.role=Music`). EQ, preamp, per-track `loudnessDb` normalization, smooth gain ramping, and optional RMS loudness compression run in pure Rust inside the audio callback.
- 🧩 **Stream solving:** Bundles official Unlicense `yt-dlp/ejs` inside an embedded QuickJS (`rquickjs`) worker thread that runs only when resolving a track URL and exits after 30 seconds of idle time (`0 MB` steady-state JS heap, zero Node.js or Python dependency).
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
- `crates/swampbox-daemon` — native audio player (`player/`, `pw_shim.c`), zero-thread `sd-bus` MPRIS2 (`mpris.rs`, `mpris_shim.c`), playback engine (`engine/`), offline audio store (`offline.rs`), InnerTube client, parsers (`parse.rs` + golden fixtures), bundled `yt-dlp/ejs`, auth, art proxy, Unix socket server
- `crates/swampbox-cli` — single zero-`clap` `swampbox` daemon + CLI binary
- `manifest.json`, `Service.qml`, `BarWidget.qml`, `ui/`, `player/`, `panel/`, `views/`, `theme/`, `lib/`, `i18n/` — Omarchy 4.5+ QML plugin with live `Commons.Translations` localization
- `bin/swampbox` — launcher wrapper (downloads verified prebuilt `x86_64` releases with `cargo build` fallback)
- `scripts/check.sh` & `scripts/bench.sh` — full validation suite and live RAM/binary/LOC footprint benchmark
- `.github/workflows/ci.yml` — CI running `cargo fmt`, `cargo clippy -D warnings`, `cargo test`, and `node --test`
- `.github/workflows/release.yml` — tagged `v*` release workflow publishing `swampbox-linux-x86_64.tar.gz`, `SHA256SUMS`, and `source.sha256`

Run the full check suite (formatting, Clippy `-D warnings`, Rust tests, JS model/i18n/launcher tests, `qmllint`, `omarchy plugin validate`, and `omarchy agent look plugin`):

```bash
./scripts/check.sh
```

---

## 📄 License

[MIT](LICENSE)
