# Changelog

## Philosophy

A few things Swampbox tries to stick to:

1. **Native over wrapped.** A music player sits in the background all day. It should feel like part of your desktop, not eat 500 MB of RAM running a hidden copy of Chromium just to play audio.
2. **Don't strip out the good stuff.** Being lightweight shouldn't mean settling for a bare-bones player. Gapless playback, 10-band EQ, loudness normalization, a live visualizer, offline downloads, synced lyrics, Command Palette, Hint Mode, MPRIS2 controls, and Brand Account switching all belong in the same app.
3. **Keep the codebase tight.** Keep dependencies lean, avoid idle background threads, let short-lived work (like the QuickJS stream solver) shut itself down when idle, and keep pruning dead layers so bloat doesn't creep in over time.
4. **Local-first and private.** Strict `0600` local session and socket permissions, a loopback-only allowlisted artwork proxy, zero telemetry, and a clean one-command uninstall.

## v4.0.0: Radical Slimming & Hardening

> ✨ *Now with 50% less memory, half the binary size, and 100% of the music.*

Same Swampbox UX with zero features cut (including embedded QuickJS for YouTube Music stream solving), rebuilt from the ground up to drop 173 crates, cut the stripped binary in half, trim idle memory by more than 50%, and eliminate UI open stalls and playback edge-case bugs.

### Performance & Footprint (v3.4.0 → v4.0.0)

Measured live on Arch / Omarchy via `scripts/bench.sh` (signed in, MPRIS2 active):

| Metric | v3.4.0 | **v4.0.0** | Delta |
| :--- | :--- | :--- | :--- |
| **Release Binary (stripped, fat LTO)** | `6.53 MB` | **`3.15 MB`** *(7 linked libs)* | **-51.8% (-3.38 MB)** |
| **Cargo Packages (`Cargo.lock`)** | `237` | **`64`** *(9 direct deps)* | **-73.0% (-173 crates)** |
| **Live Daemon RSS (idle)** | `19.22 MB` | **`~9.0 MB`** | **~-53%** |
| **Live Daemon RAM (actively playing)** | `19.22 MB` *(idle baseline)* | **`15.50 MB` RSS / `9.00 MB` PSS / `5.36 MB` PrivateDirty** | Lighter *while playing* than v3.4.0 was idle |
| **Daemon Threads** | `7` | **`5`** *(playing)* | **-2 threads** |
| **QML / JS LOC** | `10,194` | **`9,210`** | **-984 LOC (-9.7%)** |
| **Total First-Party LOC** | `23,509` | **`26,024`** *(13,936 prod Rust + 2,608 Rust tests + 529 C + 9,210 QML/JS)* | In-tree HTTP & WebM/MP4 demuxer + expanded test suite |

### Responsiveness & UX Improvements
- **4x faster cold Library/Settings open (`1,219 ms → 307 ms` on Wayland, `~15 ms` warm):** Lazy-loaded `Glyph` (`IconImage`) and `PanelToolTip` (avoiding dozens of empty theme-icon lookups on hidden buttons) and lazy-loaded `LibraryPanel` tabs.
- **Fast keep-alive networking (`12–19 ms` warm InnerTube API, `782 ms → 455 ms` for 24 uncached art tiles):** Fixed TLS 1.3 `NewSessionTicket` handling in pooled socket liveness checks using non-destructive `MSG_PEEK | MSG_DONTWAIT`, added HTTP/1.1 keep-alive to the loopback artwork proxy, debounced art-cache LRU eviction into a single-flight background sweep, and sized the Tokio blocking pool to 16 short-lived threads.
- **Faster first Play after restart:** Persisted EJS player metadata (`latest.json`, 6h TTL) on disk to skip cold HTML scraping after daemon restart, and prewarmed the restored track's stream URL on startup.
- **Flicker-free Command Palette:** Replaced per-delegate `MouseArea` hover/click handlers with a single persistent `HoverHandler` + `TapHandler` on the results list, anchored pointer tracking across typing and keyboard navigation, and blocked hover leakage through the scrim and card.

### What Changed Under the Hood
- **Pure-Rust HTTP/1.1 keep-alive + `rustls` client (`http.rs`):** Dropped `reqwest`, `hyper`, `h2`, `url`, `tempfile`, `rustls-native-certs`, and `percent-encoding`, keeping connection pooling, chunked/gzip decoding, cross-host redirect header stripping, and `0600` atomic downloads in-tree.
- **Pure-Rust WebM/MP4/DASH demuxer + universal 48 kHz audio pipeline:** Replaced `symphonia` with a focused in-tree WebM/MP4/DASH demuxer feeding `libopus` and lazily loaded `libfdk-aac`, added a 48 kHz `StereoResampler` so crossfades work seamlessly across 44.1 kHz AAC and 48 kHz Opus tracks, disabled trailing-silence early-EOF trimming while crossfade is active, and added automatic PipeWire stream release after 5 minutes idle.
- **Zero-thread `sd-bus` (`libsystemd.so.0`) MPRIS2 shim:** Replaced `zbus` with a small C vtable shim (`crates/swampbox-daemon/src/mpris_shim.c`) driven directly via Tokio `AsyncFd` on the daemon's single `current_thread` async loop.
- **Dropped `clap`, `tracing`, `tracing-subscriber`, `thiserror`, `hex`, `sha1`, and `sha2`:** Swapped out heavy CLI, logging, error proc-macro, and crypto-trait crates for a small zero-dep synchronous CLI, a `RUST_LOG`-aware `log` stderr logger, standard `Display`/`Error` impls, an RFC 3174 `sha1_hex` helper, and gzip-compressed bundled EJS assets.
- **Rust core, engine & QML cleanup:** Removed middleman RPC enums, collapsed 6 engine `RwLock`s into a single `EngineState` lock, unified ring buffers into `SpscRing<N>`, decoded Opus directly into `pending_pcm`, switched `RowList.qml` delegates to a single `Loader` across 4 `Component`s, lifted `CommandPalette`/`HintOverlay`/`ToastPill` into `GlassPopup.qml`, extracted `TextField.qml`, and moved CLI IPC handling to a single plugin-wide handler in `Service.qml`.
- **Expanded automated test suite (`scripts/check.sh`):** 57 Rust tests (loopback HTTP/range streaming, synthetic WebM/MP4/DASH demuxing, 44.1→48 kHz resampler continuity, EJS disk cache round-trip, and a 100-track cached offline decode/seek stress test), 19 Node tests, plus `scripts/qml_smoke.sh` exercising all 18 QML views/components offscreen with zero scene warnings.
