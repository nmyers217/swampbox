# Swampbox Roadmap & Backlog

A lightweight backlog of ideas for making Swampbox the best way to listen to YouTube Music on Omarchy.

## Keyboard & Quality-of-Life Experiments

- [ ] **Customizable global & in-app hotkeys** — Remap Hyprland global shortcuts and in-app keybindings directly in Settings.

## Desktop Polish & Power-User Features

- [ ] **ListenBrainz / Last.fm scrobbling** — Optional toggle in Settings for lightweight native scrobbling.
- [ ] **Discord Rich Presence** — Optional toggle over local Discord IPC.
- [ ] **Offline track caching** — Pin liked songs or playlists locally for offline playback.

## Recently Shipped

- [x] **Annotated quick-jump key hints (Hint Mode — `f` or `Ctrl+J`)** — Added a Vimium-style spatial jump overlay (`ui/HintOverlay.qml` + prefix-free `generateHintCodes`/`matchHints` in `lib/Model.js`) that discovers visible, viewport-clipped buttons, tabs, drawers, toggles, search inputs, list rows, and shelf/grid cards across Mini-Player and Library Panel, stamps compact home-row keycap badges with live prefix narrowing, and displays a compact context-aware shortcut strip at the bottom.
- [x] **Command palette (`Ctrl+K` or `:`)** — Added a shared fuzzy-search launcher (`ui/CommandPalette.qml` + `fuzzyScore`/`filterCommands` in `lib/Model.js`) available in both Mini-Player and Library Panel to jump straight to tabs, settings sections, cached YouTube Music playlists, Mini-Player drawers, EQ presets, PipeWire audio outputs, sleep timer presets, visualizer/showcase modes, and playback or engine actions.
- [x] **Live audio visualizer** — Added a hybrid live audio visualizer (`player/AudioVisualizer.qml`) fed directly from `player/`'s PipeWire RT PCM tap via an on-demand 30 Hz `visualizer.subscribe` stream (zero CPU/IPC when closed, paused, or disabled): a silky ambient backdrop wave rising softly behind the frosted-glass Mini-Player in Full/Compact sizes, plus a dedicated 212 px Showcase mode (alongside CD Wheel & Cover Flow) with Spectrum (peak-hold caps & glass reflection), Liquid Waveform, and Radial Album Halo views.
- [x] **Crossfade & silence trimming** — Added optional equal-power track crossfade (`Off`, `2s`, `4s`, `6s`, `8s`, `12s`, loudness-matched across track boundaries) and leading/trailing silence trimming (`-50 dBFS` threshold with 5 ms de-click fade-in and safety caps) in `player/` and Settings (off by default to preserve album pacing).
- [x] **Drop the Node.js dependency (`rquickjs`)** — Replaced the Node.js subprocess worker in `ejs.rs` with an embedded, idle-exiting QuickJS (`rquickjs`) worker thread running the bundled `yt-dlp/ejs` solver directly inside the Rust binary (`0 MB` steady-state JS heap after 30s idle, `6.6 MB` single binary, zero runtime dependency on Node.js).
- [x] **Prebuilt binaries via GitHub Releases** — Added `.github/workflows/release.yml` to publish `swampbox-linux-x86_64.tar.gz`, `SHA256SUMS`, and `source.sha256` on `v*` tags, with `bin/swampbox` verifying source-hash parity, SHA-256 checksum, and `--version` compatibility before installing (and falling back cleanly to `cargo build`), plus automated launcher tests in `lib/tests/launcher.test.mjs`.
- [x] **GitHub Actions CI** — Added `.github/workflows/ci.yml` running `cargo fmt --all -- --check`, `cargo clippy --all-targets -- -D warnings`, `cargo test`, and `node --test lib/tests/*.test.mjs` on push and PR.
- [x] **Golden fixture tests (`parse.rs`) & queue unit tests (`engine/queue.rs`)** — Added InnerTube fixture tests (`search`, `album`, `playlist`, `artist`, `watch`, `lyrics`) and unit tests for queue `add`, `move`, `remove`, `shuffle`, and `next_track_target`.
- [x] **Typed `Track` struct in `swampbox-core` & `engine`** — Replaced `Vec<serde_json::Value>` in `QueueState` and `PersistedPlayback` with typed `Track` / `TrackRef` structs while preserving exact JSON wire and disk compatibility.
- [x] **Split `engine.rs` and `player.rs` into focused submodules** — Modularized `player/` (`ring`, `dsp`, `pipewire`, `http_source`, `decoder`, `mod`) and `engine/` (`queue`, `persistence`, `handlers`, `mod`) with `unsafe_code` isolated to FFI/ring modules.
- [x] **Wire `i18n/en.json` localization across QML** — Added `SwampTheme.Strings` singleton (`Commons.Translations`) backed by a complete `i18n/en.json` catalog (including CLDR plural entries) and wired all user-facing strings across Mini-Player, Drawers, Library Panel, and views, with an automated test verifying key coverage.
- [x] **Sync version strings** — Replaced hardcoded `"Swampbox/2.0"` user-agent in `art.rs` and `"3.0.0-native"` in `engine` with `CARGO_PKG_VERSION` / `swampbox_core::VERSION`, plus a lockstep test covering `Cargo.toml`, `manifest.json`, and `lib/Model.js`.
- [x] **Gapless playback & next-track prefetch** — Pre-resolves the next track's stream URL and buffers its first 256 KB chunk ~15 s before track end for sample-accurate gapless transitions and instant skips.
- [x] **Per-track loudness normalization (`loudnessDb`)** — Reads per-format / `audioConfig.loudnessDb` from InnerTube's `/player` response and applies attenuate-only `-14 LUFS` normalization in `player.rs` (with a live Settings toggle).
- [x] **Auto-heal expired stream URLs after long pauses** — Catches HTTP 403/410 from expired `googlevideo.com` URLs on resume, transparently re-resolves the track, and seeks back to the saved timestamp.
- [x] **Full in-app keyboard navigation** — WCAG-inspired `Tab`/`Shift+Tab`, `Arrow`, `Enter`/`Space`, and `Esc` focus navigation with visible focus rings across the Mini-Player, inline drawers (EQ/Queue/Sleep/Output), Library Panel (shelves, grids, lists, Lyrics, Settings), and Save to Playlist dialog.

