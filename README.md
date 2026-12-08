<div align="center">

# Swampbox

**A native Rust YouTube Music player for the [Omarchy](https://omarchy.org) desktop shell.**

Zero persistent browser · **~15 MB RAM** while playing 395 kbps Opus · **5.7 MB** single binary · **7** shared libs · Direct PipeWire audio & MPRIS2

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Omarchy](https://img.shields.io/badge/Omarchy-4.5%2B-89b4fa.svg)](https://omarchy.org)
[![Rust](https://img.shields.io/badge/Engine-Pure%20Rust%20%2B%20PipeWire-f38ba8.svg)](#architecture)

<br />

<img src="docs/desktop-preview.jpg" alt="Swampbox on the Omarchy desktop" width="100%" />

<br /><br />

<img src="docs/player-closeup.jpg" alt="Swampbox frosted-glass Mini-Player and bar controls" width="420" />

</div>

---

## Why Swampbox v3?

Most desktop YouTube Music players wrap an entire Chromium/Electron instance that sits at **500–700 MB of RAM** all day just to play audio.

Swampbox v3 replaces the browser engine completely with a **single 5.7 MB Rust binary** (`swampbox`) that speaks YouTube Music's InnerTube API directly, decodes Opus/AAC natively, runs a 10-band biquad EQ in pure Rust, and streams straight to a native PipeWire node.

| Metric | Browser / Electron wrapper | **Swampbox v3** |
| :--- | :--- | :--- |
| **Active playback RAM (395 kbps Opus)** | ~500–730 MB RSS | **15.6 MB RSS** (`9.9 MB PSS` · `4.7 MB PrivateDirty`) |
| **Idle RAM (ready in background)** | ~300 MB RSS | **9.2 MB RSS** (`5.8 MB PSS` · `1.4 MB PrivateDirty`) |
| **Binary size** | ~150+ MB | **5.7 MB** (fat LTO, `opt-level = "z"`, stripped) |
| **Shared library deps (`ldd`)** | 200+ | **7** (`libpipewire-0.3`, `libopus`, `libc`, `libm`, `libgcc_s`, `ld-linux`, `vdso`) |
| **Track start latency** | ~1–2 s | **~200–300 ms** |

---

## Highlights

### Native Audio & DSP
- **High-Bitrate Streaming:** Plays YouTube Music Premium **395 kbps Opus** (`itag=774`) and **261 kbps AAC** (`itag=141`) over bounded 256 KB HTTP byte-range chunks with fast seeking and automatic retry.
- **Direct PipeWire Output:** Native real-time `libpipewire-0.3` playback node (`Swampbox`, `media.role=Music`) with seamless Bluetooth/AirPods device hot-switching and zero PulseAudio/FFmpeg/mpv overhead.
- **Pure-Rust 10-Band EQ & Loudness:** Lock-free real-time 10-band biquad equalizer (`32 Hz – 16 kHz`) with presets, preamp, smooth volume/mute gain ramping, and optional RMS loudness normalization + soft-clip limiter.
- **Native MPRIS2 & Session Resume:** First-class `org.mpris.MediaPlayer2.swampbox` D-Bus service for system media keys and Bluetooth controls, plus automatic persistence of your queue, track, timestamp, volume, and EQ across restarts.

### HiDPI Frosted-Glass UI
- **Bar Widget:** Album art with live progress ring, inline `prev` / `play-pause` / `next` controls, optional track title mode, rich hover preview card, scroll for volume, and `Shift + scroll` to seek.
- **Mini-Player:** `Full`, `Compact`, and `Small` sizes, `CD Wheel` and `Cover Flow` artwork views, dynamic album-art color bloom, and inline drawers for **EQ**, **Sleep Timer** (with smooth fade-out), **PipeWire Output Switcher**, and **Quick Queue**.
- **Keyboard-First Library Panel:** Fast **Home & Search** (live suggestions + type filters), **Library** (Playlists, Liked Songs, Albums, Artists in Grid/List views), **Queue** (reorder, remove, jump, autoplay paging), **Synced & Plain Lyrics**, **History**, **Save-to-Playlist** (duplicate check + create new), and **Settings**.
- **OAuth-Like Login & Brand Accounts:** One-click Google Sign-In popup that auto-closes on completion, automatic background cookie rotation, and a native **Active Channel / Brand Account** switcher in Settings.

---

## Install (Omarchy 4.5+)

### Prerequisites

| Dependency | Purpose | Typical Arch / Omarchy package |
| :--- | :--- | :--- |
| **Omarchy 4.5+** | Hyprland + Quickshell + PipeWire (`pactl`, `notify-send`) | Included with Omarchy |
| **`pipewire` & `opus`** | Native audio output & Opus decoding (7 `.so` deps total) | Included with Omarchy (`pacman -S pipewire opus`) |
| **Rust (`cargo`)** | Compiles the single native binary automatically on first launch | `mise use -g rust@stable`, `rustup`, or `pacman -S rust` |
| **Node.js (`node`)** | Runs bundled `yt-dlp/ejs` briefly on track start, then self-exits (`0 MB` steady-state RAM) | `mise use -g node@lts` or `pacman -S nodejs` |
| **Chromium-family browser** | Used **only once** for the Google Sign-In popup (closed immediately after login) | `chromium`, `brave`, `google-chrome-stable`, or `vivaldi-stable` |

### One-command install

```bash
omarchy plugin install https://github.com/nmyers217/swampbox --enable
omarchy restart shell
```

On first launch, `bin/swampbox` compiles the release binary into `~/.local/share/ogremagi.swampbox/bin/swampbox` (using `~/.cache/ogremagi.swampbox/target` so the plugin's git checkout stays completely clean for `omarchy plugin update`).

Click the Swampbox icon in your bar (or press `Super + Alt + M`) and click **Sign in** to link your YouTube Music account. If you use a YouTube Brand Account / sub-channel, pick it directly in **Settings → Account → Active Channel**.

### Update

```bash
omarchy plugin update ogremagi.swampbox
omarchy restart shell
```

### Clean Uninstall

Stop the daemon and remove all local data, session cookies, caches, and runtime files, then remove the plugin from Omarchy:

```bash
~/.config/omarchy/plugins/ogremagi.swampbox/bin/swampbox uninstall
omarchy plugin remove ogremagi.swampbox
omarchy restart shell
```

---

## Controls, Shortcuts & CLI

### Bar Gestures
| Gesture | Action |
| :--- | :--- |
| **Left-click cover** | Toggle Mini-Player |
| **Inline bar buttons** | Previous · Play/Pause · Next |
| **Middle-click** | Play / Pause |
| **Right-click** | Next track |
| **Scroll** | Volume ±5% |
| **Shift + Scroll** | Seek ±10s |

### Global Hotkeys *(conflict-safe, toggleable in Settings)*
| Shortcut | Action |
| :--- | :--- |
| `Super + Alt + M` | Toggle player |
| `Super + Alt + P` | Play / Pause |
| `Super + Alt + N` | Next track |
| `Super + Alt + B` | Previous track |
| `Super + Alt + L` | Toggle Like |

### Library Panel Keyboard Navigation
| Key | Action |
| :--- | :--- |
| `1`–`6` | Switch tabs (`Home`, `Library`, `Queue`, `Lyrics`, `History`, `Settings`) |
| `/` | Focus Search |
| `↑` / `↓` or `j` / `k` | Move selection |
| `Enter` | Play track or open album / playlist / artist |
| `Space` | Play / Pause |
| `Backspace` / `Esc` | Go back / Close |

### CLI (`~/.config/omarchy/plugins/ogremagi.swampbox/bin/swampbox`)

```bash
swampbox status              # engine status, account, current track
swampbox toggle|open|close   # toggle the shell panel
swampbox play-pause|next|prev|like
swampbox volume 50|+5|-5     # set or adjust volume
swampbox audio-move <sink>   # move PipeWire stream to a sink
swampbox call <op> [json]    # send any raw JSON-RPC op to the daemon
swampbox events              # stream live JSON-lines push events
swampbox quit                # gracefully stop the daemon
swampbox uninstall           # stop daemon & remove all local data/caches
```

---

## Architecture

```text
BarWidget.qml / MiniPlayer / LibraryPanel  (Omarchy Quickshell QML)
        │
   Service.qml  ──(Unix socket 0600, JSON-lines)──▶  swampbox daemon (5.7 MB Rust binary)
        │                                                ├── InnerTube client (WEB_REMIX + ANDROID_MUSIC)
        │                                                ├── Stream resolver + idle-exiting yt-dlp/ejs worker
        │                                                ├── Audio pipeline: HTTP range ─▶ symphonia + libopus
        │                                                │     └─▶ Lock-free SPSC ─▶ 10-band biquad EQ ─▶ PipeWire RT
        ├── Quickshell.Services.Pipewire (sinks)         ├── Native D-Bus MPRIS2 (org.mpris.MediaPlayer2.swampbox)
        └── notify-send (cached local art)               ├── Loopback LRU Art Cache (~/.cache/ogremagi.swampbox/art)
                                                         └── Session & playback state (0600 JSON, cookie rotation)
```

### Local Data & Privacy
- **Session & Playback State (`0600`):** `~/.local/share/ogremagi.swampbox/{session.json,playback_state.json}`
- **Caches (LRU art, preprocessed EJS, Cargo build dir):** `~/.cache/ogremagi.swampbox/`
- **Runtime Unix Socket (`0600`):** `/run/user/$UID/ogremagi.swampbox/bridge.sock`
- Zero telemetry, zero open LAN ports (art proxy binds strictly to `127.0.0.1` and allowlists YouTube/Google HTTPS image hosts), and `Text.PlainText` enforced across all UI text sinks.

### Repository Layout
- `crates/swampbox-core` — shared typed models, validated RPC parser, XDG paths
- `crates/swampbox-daemon` — native Rust audio player (`player.rs` + `pw_shim.c`), InnerTube client, parsers, bundled Unlicense `yt-dlp/ejs` solver, auth/cookie rotation, MPRIS2, loopback LRU artwork cache, Unix socket server
- `crates/swampbox-cli` — single `swampbox` daemon + CLI binary
- `manifest.json`, `Service.qml`, `BarWidget.qml`, `ui/`, `player/`, `panel/`, `views/`, `theme/`, `lib/`, `i18n/` — Omarchy 4.5+ QML plugin
- `bin/swampbox` — auto-building launcher wrapper
- `scripts/check.sh` — full verification suite (`cargo fmt`, `cargo clippy -D warnings`, `cargo test`, `node --test`, `qmllint`, `omarchy plugin validate`, `omarchy agent look plugin`)

---

## Development

```bash
./scripts/check.sh
```

Runs formatting, strict Clippy lints (`-D warnings`), Rust unit tests, QML model tests, `qmllint`, `omarchy plugin validate`, and `omarchy agent look plugin`.

---

## License

[MIT](LICENSE)
