# 🎵 Swampbox

Fixing everything wrong with YouTube Music on the desktop of the future. Native, impossibly lightweight, and built right into your [Omarchy](https://omarchy.org) bar. The fastest, leanest, most delightful way to use YouTube Music — even better than opening it in a browser tab.

> 🚀 **Swampbox v4.0 is here:** Rebuilt from scratch in **static C11 + `musl`** — **~1.5–2.2 MiB of RAM in `btop` *while playing music***, **zero dynamic `.so` libraries**, one **1.25 MB** static binary, and **100% of the music**. Over 90% less memory than v3.4, and ~300x lighter than a browser tab. [Read the v4.0 breakdown →](CHANGELOG.md)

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

## ✨ What it does

Most desktop YouTube Music apps just wrap a whole web browser in the background and quietly eat half a gigabyte of RAM all day. Swampbox v4.0 runs as a single self-contained static C11 binary with **zero shared library dependencies** — using around **1.55 MiB in `btop` while idle** and **~1.5–2.2 MiB while actively streaming, decoding, equalizing, and visualizing music**. You can leave it running forever without even seeing a blip in your system monitor, and it still feels faster and nicer to use than a browser tab anyway.

- 🎛️ **Lives in your bar:** Album art with a live progress ring, quick play/pause/skip buttons, hover preview, scroll for volume, and `Shift + scroll` to scrub through a song.
- 💿 **A clean mini-player:** Switch between Full, Compact, and Small layouts, cycle between a spinning CD wheel, Cover Flow, and a full-size **live audio visualizer**, and open quick drawers for a **10-band equalizer**, **sleep timer** (with a gentle fade-out), **audio output switcher**, and **Up Next queue**.
- 🌊 **Live audio visualizer:** Real-time **Spectrum**, **Waveform**, and **Radial Halo** modes that react to your music. They glow softly behind the frosted-glass player or take center stage in Showcase mode, and use zero CPU when paused or closed.
- 🎶 **Gapless, crossfade & balanced sound:** Seamless transitions between tracks and instant skips, optional smooth **crossfade** (2–12 s) and **silence trimming** in Settings, automatic volume leveling between loud and quiet songs, and automatic recovery if you leave a track paused for a long time.
- 📚 **Full library & lyrics:** Browse Home, Liked Songs, Playlists, Albums, Artists, History, and live Search with synced lyrics and save-to-playlist support.
- 💾 **Offline listening:** Download Liked Songs, playlists, albums, or individual tracks for offline playback, with configurable storage limits and a dedicated **Library → Offline** tab.
- ⌨️ **Keyboard-first control:** Full `Tab` and arrow-key navigation across every control, a fuzzy-search **Command Palette** (`Ctrl + K` or `:`) for playlists, settings, outputs, and actions, plus Vimium-style **Hint Mode** (`f` or `Ctrl + J`) to jump anywhere in a keystroke or two.
- 🎧 **Picks up where you left off:** Remembers your song, queue, timestamp, volume, and equalizer settings across restarts. Works naturally with media keys, Bluetooth headphones, and YouTube Brand Accounts / channels.

## ⚡ As of Swampbox v4.0

| | Typical Browser / Electron Player | **Swampbox v4.0** |
| :--- | :---: | :---: |
| **Memory in `btop` (idle / playing)** | ~500–730 MB | **~1.55 MiB** *(~1.5–2.2 MiB playing)* |
| **App size** | ~150+ MB | **1.25 MB** *(single static `musl` binary)* |
| **Shared libraries (`ldd` / `.so`)** | 100+ | **0** *(idle and playing)* |
| **Background threads** | 30+ | **1 idle · 3 playing** |
| **Track start** | ~1–2 s | **~200–300 ms** *(instant offline)* |
| **Extra runtime required** | Chromium / Electron / Node | **None** *(zero-dep static Linux binary)* |

Want the full story on how we got a full-featured YouTube Music client under 2 MiB in `btop` with zero shared libraries? Check out [CHANGELOG.md](CHANGELOG.md).

## 🚀 Install

### What you need
- 🖥️ **Omarchy 4.5+** (with `pipewire-pulse` running — standard on Omarchy)
- 🌐 **A Chromium-based browser** (`chromium`, `brave`, `chrome`, or `vivaldi`), only opened once when you sign in to Google and closed right after
- 🛠️ **C compiler & `make`** *(optional on `x86_64`)* — Swampbox automatically grabs the verified static prebuilt binary from GitHub Releases and only falls back to a sub-second local C11 build if needed (install `musl` if building static from source)

### Install in two commands

```bash
omarchy plugin install https://github.com/nmyers217/swampbox --enable
omarchy restart shell
```

Once it shows up in your bar, click the Swampbox icon (or press `Super + Alt + M`) and click **Sign in**. If you keep your music on a YouTube Brand Account or sub-channel, open **Settings → Account** and pick your channel from the list.

### 🔄 Update

```bash
omarchy plugin update ogremagi.swampbox
omarchy restart shell
```

### 🧹 Uninstall

To stop the background service, wipe all saved session/cache files, and remove the plugin:

```bash
~/.config/omarchy/plugins/ogremagi.swampbox/bin/swampbox uninstall
omarchy plugin remove ogremagi.swampbox
omarchy restart shell
```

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

## 🔧 Under the Hood

For anyone curious about how it works or looking to poke around the code:

### 🏗️ Architecture

```text
BarWidget.qml / MiniPlayer / LibraryPanel  (Omarchy Quickshell QML)
        │
   Service.qml  ──(Unix socket 0600, JSON-lines)──▶  swampbox daemon (static C11 + musl, epoll, 0 .so libs)
        │                                                ├── Direct UDP DNS + HTTP/1.1 keep-alive + static mbedTLS 3.6.3 (TLS 1.3)
        │                                                ├── InnerTube API client (WEB_REMIX + ANDROID_MUSIC)
        │                                                ├── Stream resolver ──▶ ephemeral `swampbox __ejs-worker` (QuickJS + .qbc cache)
        │                                                ├── Audio: HTTP range / local offline ─▶ WebM/MP4 demuxer + static Opus / MIT glint_aac
        │                                                │     └─▶ 48 kHz resampler ─▶ SPSC ring ─▶ 10-band EQ ─▶ pipewire-pulse Unix socket
        ├── Quickshell.Services.Pipewire (sinks)         ├── Direct D-Bus Unix socket MPRIS2 + Hyprland socket2 watcher
        └── notify-send (cached local art)               ├── Loopback keep-alive LRU artwork cache & offline audio store (~/.cache/ogremagi.swampbox/)
                                                         └── Session & playback state (0600 JSON, background cookie rotation)
```

- 🔊 **Zero-`.so` audio pipeline:** Streams HTTP byte-range chunks (or local offline files) through an in-tree C11 WebM/MP4/DASH demuxer into static decoder-only `libopus 1.5.2` (BSD-3) or our pure-C11 MIT `glint_aac` AAC-LC decoder (`15.3 KB`, `81.8 dB` SNR vs `libfdk-aac`), resamples to a unified 48 kHz pipeline for seamless crossfading across 44.1/48 kHz tracks, applies 10-band biquad EQ, loudness normalization, crossfade, and silence trimming, and streams directly over `$XDG_RUNTIME_DIR/pulse/native` (`pipewire-pulse` native socket protocol — releasing automatically after 5 minutes idle).
- 🧩 **Ephemeral stream solving:** Bundles official Unlicense `yt-dlp/ejs` inside QuickJS, launched on demand as an isolated `swampbox __ejs-worker` subprocess with disk-cached QuickJS bytecode (`solver-*.qbc`) that exits after 10 seconds idle. No Node.js, no Python, and QuickJS's VM and heap never touch the daemon's memory space.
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
- `c/src/core/`: allocator/buffer/JSON/SHA-1/config/model/`epoll` event loop
- `c/src/net/`: direct UDP DNS, static `mbedTLS 3.6.3` TLS 1.3, HTTP/1.1 keep-alive pool, loopback art proxy
- `c/src/ytm/`: InnerTube client & parsers, auth/cookie rotation, stream resolver, ephemeral QuickJS `yt-dlp/ejs` worker
- `c/src/audio/`: WebM/MP4/DASH demuxer, static `libopus` + MIT `glint_aac` decoder, 48 kHz resampler, SPSC ring, 10-band EQ/DSP/FFT viz, direct `pipewire-pulse` socket client
- `c/src/desktop/`: direct D-Bus wire-protocol MPRIS2, Hyprland `socket2` watcher, audio sink control
- `c/src/app/`: playback engine, queue, persistence, offline store, Unix socket RPC server, CLI
- `c/vendor/`: minimal static `mbedTLS 3.6.3`, decoder-only `opus 1.5.2`, pure-C11 MIT `glint_aac`, `quickjs-ng`, `tinfl`, and gzipped `yt-dlp/ejs`
- `manifest.json`, `Service.qml`, `BarWidget.qml`, `ui/`, `player/`, `panel/`, `views/`, `theme/`, `lib/`, `i18n/`: Omarchy 4.5+ QML plugin
- `bin/swampbox`: launcher wrapper (verified static prebuilt `x86_64` releases with `make -C c release` fallback; set `SWAMPBOX_FORCE_BUILD=1` to always build locally)
- `scripts/check.sh`, `scripts/qml_smoke.sh`, & `scripts/bench.sh`: full validation suite (6 ASan/UBSan/LSan C11 suites, 19 JS tests, `qmllint`, offscreen Quickshell smoke test) and live `btop` footprint benchmark

```bash
./scripts/check.sh
```

See [CHANGELOG.md](CHANGELOG.md) for release notes and [ROADMAP.md](ROADMAP.md) for what's next.

## 📄 License

[MIT](LICENSE)
