# Swampbox Roadmap & Backlog

A lightweight backlog of ideas for making Swampbox the best way to listen to YouTube Music on Omarchy.

## Distribution & Dependencies

- [ ] **Prebuilt binaries via GitHub Releases** — Add a GitHub Actions workflow to publish `x86_64` binaries on tagged releases, with `bin/swampbox` downloading the matching binary and falling back to `cargo build` if unavailable.
- [ ] **Drop the Node.js dependency** — Explore embedding QuickJS (`rquickjs`) to run `yt-dlp/ejs` directly inside the Rust binary, making Swampbox a single self-contained binary with faster cold starts.
- [ ] **Runtime-updatable `yt-dlp/ejs` cache** — Optionally fetch and cache updated `yt-dlp/ejs` solver bundles on solve failure so Swampbox self-heals when YouTube changes `base.js`.

## Desktop Polish & Power-User Features

- [ ] **Crossfade & silence trimming** — Optional Settings toggles for configurable track crossfade (e.g. 1–12 s overlap) and start/end silence trimming (skipping near-zero PCM below a threshold), kept off by default to preserve album pacing.
- [ ] **Live audio visualizer** — Subtle spectrum/waveform bar in the mini-player fed directly from `player.rs`'s PCM stream.
- [ ] **ListenBrainz / Last.fm scrobbling** — Optional toggle in Settings for lightweight native scrobbling.
- [ ] **Discord Rich Presence** — Optional toggle over local Discord IPC.
- [ ] **Offline track caching** — Pin liked songs or playlists locally for offline playback.

## Tech Debt & Maintenance

- [ ] **GitHub Actions CI** — Run `cargo fmt --check`, `cargo clippy -D warnings`, `cargo test`, and `node --test` on every push and PR.
- [ ] **Golden fixture tests for `parse.rs` & queue tests for `engine.rs`** — Add snapshot tests for InnerTube responses (`search`, `album`, `playlist`, `artist`, `watch`, `lyrics`) and unit tests for queue operations (`add`, `move`, `remove`, `shuffle`) so YouTube schema changes are caught fast.
- [ ] **Typed `Track` struct in `engine.rs`** — Replace `Vec<serde_json::Value>` in `QueueState` with a typed `Track` struct to eliminate repeated `.get("videoId").and_then(Value::as_str)` lookups.
- [ ] **Split `engine.rs` and `player.rs` into submodules** — Separate `player.rs` (DSP/EQ, SPSC ring, HTTP range source, PipeWire FFI) and `engine.rs` (queue/playback, InnerTube handlers, persistence) into smaller focused modules.
- [ ] **Resolve `i18n/en.json` usage** — `BarWidget.qml` loads `i18n/en.json`, but QML strings are currently hardcoded English; either wire translations through or drop the unused scaffolding.
- [ ] **Sync version strings** — Replace hardcoded `"Swampbox/2.0"` user-agent in `art.rs` with `swampbox_core::VERSION` and keep `Cargo.toml` / `manifest.json` / `Model.js` versions in lockstep.

## Recently Shipped

- [x] **Gapless playback & next-track prefetch** — Pre-resolves the next track's stream URL and buffers its first 256 KB chunk ~15 s before track end for sample-accurate gapless transitions and instant skips.
- [x] **Per-track loudness normalization (`loudnessDb`)** — Reads per-format / `audioConfig.loudnessDb` from InnerTube's `/player` response and applies attenuate-only `-14 LUFS` normalization in `player.rs` (with a live Settings toggle).
- [x] **Auto-heal expired stream URLs after long pauses** — Catches HTTP 403/410 from expired `googlevideo.com` URLs on resume, transparently re-resolves the track, and seeks back to the saved timestamp.
- [x] **Full in-app keyboard navigation** — WCAG-inspired `Tab`/`Shift+Tab`, `Arrow`, `Enter`/`Space`, and `Esc` focus navigation with visible focus rings across the Mini-Player, inline drawers (EQ/Queue/Sleep/Output), Library Panel (shelves, grids, lists, Lyrics, Settings), and Save to Playlist dialog.

