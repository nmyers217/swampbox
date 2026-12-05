# Swampbox

A full-featured, HiDPI **YouTube Music** player plugin for the [Omarchy](https://omarchy.org) desktop shell (`ogremagi.swampbox`), powered by a native Rust daemon and a modern ES2022+ page agent.

<p align="center">
  <img src="docs/desktop-preview.jpg" alt="Swampbox on the Omarchy desktop" width="100%" />
</p>

<p align="center">
  <img src="docs/player-closeup.jpg" alt="Swampbox frosted-glass Mini-Player and bar controls" width="420" />
</p>

---

## Highlights

- **Crisp HiDPI & Frosted-Glass UI:** Native FreeType hinting (`Text.NativeRendering` + `PreferVerticalHinting`), DPR-exact `IconImage` SVG glyphs, GPU `Shape.CurveRenderer` spinning CDs & progress rings, album-art color bloom, and clean runtime Hyprland blur (`ignore_alpha = 0.6`).
- **Bar Controls & Hover Preview:** Album art + progress ring, inline `prev` / `play-pause` / `next` buttons, optional track title mode, rich hover card, scroll for volume, and `Shift+scroll` to seek.
- **Full-Featured Mini-Player:** `Full`, `Compact`, and `Small` sizes, `CD Wheel` & `Cover Flow` artwork modes, audio quality badge, ad skipping, and expandable inline drawers for a **10-band WebAudio EQ** (with presets, preamp, and loudness compressor), **Sleep Timer** (with smooth fade-out), **reactive PipeWire output switching**, and **Quick Queue**.
- **Keyboard-First Library Panel:** Instant **Home & Search** (suggestions + type filters), **Library** (Playlists, Liked Songs, Albums, Artists with Grid/List views), **Queue** (reorder, remove, jump, autoplay paging), **Synced & Plain Lyrics**, **History**, **Detail Views**, **Save-to-Playlist** (with duplicate check & create new), and complete **Settings** (including **YouTube Brand Account / Channel switching**).
- **Native Rust Backend (`swampbox`):** Single static binary managing a hidden Chromium engine over `--remote-debugging-pipe` (fds 3 & 4, no open TCP ports), a `0600` Unix JSON-RPC socket, runtime Hyprland silent-workspace rules (`special:swampbox`), on-demand per-app PipeWire stream routing, and a **bounded disk-backed LRU artwork cache + loopback HTTP/1.1 proxy** (eliminating CDN HTTP/2 `GOAWAY` throttling and powering track-change notifications with album art).
- **Real Playlist Queuing & Brand Accounts:** Embedded zero-dependency ES2022+ page agent that attaches `X-Goog-PageId` for YouTube Brand Accounts and strictly prefers real playlist IDs (`LM`, `PL...`, `OLAK5uy...`) over YouTube's `RD*` radio endpoints.

---

## Install (Omarchy 4.5+)

### Prerequisites
- **Omarchy 4.5+** with Hyprland and PipeWire (`pactl`, `notify-send`)
- A **Chromium-family browser** (`/usr/bin/chromium`, `brave`, `google-chrome-stable`, `vivaldi-stable`, or `microsoft-edge-stable`)
- **Rust toolchain (`cargo`)** to compile the native daemon automatically on first launch (`mise use -g rust@stable`, `rustup`, or `pacman -S rust`)

### One-command install from GitHub

```bash
omarchy plugin install https://github.com/nmyers217/swampbox --enable
omarchy restart shell
```

On first launch, `bin/swampbox` automatically builds the release Rust binary into `~/.local/share/ogremagi.swampbox/bin/swampbox` (using `~/.cache/ogremagi.swampbox/target` so the plugin's git checkout stays clean for `omarchy plugin update ogremagi.swampbox`).

Click the Swampbox icon in your bar (or press `Super + Alt + M`) and click **Sign in** to link your YouTube Music account. If you use a YouTube Brand Account / sub-channel, open **Settings → Account → Switch Brand Account / Channel**.

---

## Controls & Shortcuts

### Bar Gestures
| Action | Effect |
| :--- | :--- |
| **Left-click cover** | Toggle Mini-Player |
| **Inline bar buttons** | Previous · Play/Pause · Next |
| **Middle-click** | Play / Pause |
| **Right-click** | Next track |
| **Scroll** | Volume ±5% |
| **Shift + Scroll** | Seek ±10s |

### Global Hotkeys (conflict-safe, configurable in Settings)
- `Super + Alt + M` — Toggle player
- `Super + Alt + P` — Play / Pause
- `Super + Alt + N` — Next track
- `Super + Alt + B` — Previous track
- `Super + Alt + L` — Toggle Like

### Library Panel Keyboard Navigation
- `1`–`6` — Switch tabs (`Home`, `Library`, `Queue`, `Lyrics`, `History`, `Settings`)
- `/` — Focus Search
- `↑` / `↓` or `j` / `k` — Move selection
- `Enter` — Play track or open album/playlist/artist
- `Space` — Play / Pause
- `Backspace` / `Esc` — Go back / Close

### CLI (`~/.config/omarchy/plugins/ogremagi.swampbox/bin/swampbox`)
```bash
swampbox status              # engine status, account, current track
swampbox toggle|open|close   # toggle the shell panel
swampbox play-pause|next|prev|like
swampbox volume 50|+5|-5
swampbox call <op> [json]    # send any JSON-RPC command to the daemon
swampbox events              # stream live push events
```

---

## Architecture

```text
BarWidget.qml / MiniPlayer / LibraryPanel
        │
   Service.qml  ──(Unix socket 0600, JSON-lines)──▶  swampbox daemon (Rust / tokio)
        │                                                ├── CDP pipe (fds 3 & 4) ──▶ Hidden Chromium (special:swampbox)
        │                                                │     └── Embedded ES2022+ page agent (InnerTube + WebAudio EQ)
        ├── Quickshell.Services.Pipewire (sinks)         ├── Loopback LRU Art Cache (~/.cache/ogremagi.swampbox/art)
        └── notify-send (cached local art)               ├── Hyprland 0.56 runtime rules & reload guard
                                                         └── On-demand per-app PipeWire stream router
```

### Repository Layout
- `crates/swampbox-core` — shared typed models, validated RPC parser, XDG paths
- `crates/swampbox-daemon` — Chromium CDP pipe controller, Hyprland rules, LRU artwork proxy, PipeWire router, Unix socket server
- `crates/swampbox-cli` — `swampbox` daemon + CLI binary
- `agent/` — modular ES2022+ page agent (`parse`, `innertube`, `eq`, `player`, `bootstrap`) embedded via `include_str!` + `node --test` fixtures
- `manifest.json`, `Service.qml`, `BarWidget.qml`, `ui/`, `player/`, `panel/`, `views/`, `theme/`, `lib/`, `i18n/` — Omarchy 4.5 QML plugin
- `bin/swampbox` — auto-building launcher wrapper
- `scripts/check.sh` — runs `cargo fmt --check`, `cargo clippy --all-targets -- -D warnings`, `cargo test`, `node --test`, `qmllint`, `omarchy plugin validate`, and `omarchy agent look plugin`

---

## License

[MIT](LICENSE)
