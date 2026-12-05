# Swampbox

A native-Rust + HiDPI QML YouTube Music player plugin for the [Omarchy](https://omarchy.org) desktop shell (`ogremagi.swampbox`).

## Features

- **Native Rust daemon & CLI (`swampbox`):** Single static binary managing a hidden Chromium session over `--remote-debugging-pipe` (fds 3 & 4), a `0600` Unix JSON-RPC socket, runtime Hyprland rules (`special:swampbox`), per-app PipeWire stream routing, and a bounded LRU disk artwork cache + loopback HTTP/1.1 proxy (eliminating CDN HTTP/2 `GOAWAY` throttling).
- **Embedded modern ES2022+ page agent:** Zero-dependency InnerTube & player integration embedded directly into the Rust binary via `include_str!`, with native YouTube Brand Account (`X-Goog-PageId`) support, real playlist queuing (`LM`/`PL...` over `RD*` radio), WebAudio 10-band EQ + compressor, and ad skipping.
- **HiDPI Omarchy QML UI:**
  - **Bar widget:** GPU `CurveRenderer` round cover + progress ring, inline `prev` / `play-pause` / `next` controls, hover preview card, scroll volume & `Shift+scroll` seek.
  - **Mini-Player:** Full / Compact / Small sizes, CD Wheel & Cover Flow artwork modes, album-art color bloom + optional Hyprland frosted glass (`ignore_alpha = 0.6`), and inline drawers for 10-band EQ, Sleep Timer, reactive PipeWire output switching, and Quick Queue.
  - **Keyboard-first Library Panel:** Home & instant Search (with suggestions & filters), Library (Playlists, Liked Songs, Albums, Artists), Queue (reorder/remove/jump/paging), Synced & plain Lyrics, History, Detail views, Save-to-Playlist, and full Settings (including Brand Account channel switching).
  - **Rich notifications:** Markup-neutralized desktop track notifications with locally cached album artwork.

## Layout

- `crates/swampbox-core` — shared typed models, validated RPC commands, XDG paths
- `crates/swampbox-daemon` — Chromium CDP pipe controller, Hyprland rules, PipeWire router, LRU artwork proxy, Unix socket server
- `crates/swampbox-cli` — `swampbox` daemon + CLI binary
- `agent/` — modular ES2022+ page agent + `node --test` fixtures
- `plugin/` — Omarchy 4.5 QML plugin (`manifest.json`, `Service.qml`, `BarWidget.qml`, `ui/`, `player/`, `panel/`, `views/`)
- `scripts/check.sh` — full verification suite (`cargo clippy -D warnings`, `cargo test`, `node --test`, `qmllint`, `omarchy plugin validate`, `omarchy agent look plugin`)
- `scripts/install.sh` — builds release binary and installs to `~/.config/omarchy/plugins/ogremagi.swampbox`

## Build & Install

```bash
./scripts/check.sh
./scripts/install.sh
omarchy bar put ogremagi.swampbox --section centerEnd
omarchy restart shell
```

## License

MIT
