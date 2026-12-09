# Changelog

## Philosophy

Swampbox is built around four simple principles:

1. **Native over wrapped:** A music player runs quietly in the background all day — it should feel like part of your desktop, not cost a 500 MB Chromium process just to stream audio.
2. **Zero UX compromises:** Lightweight software shouldn't mean a stripped-down experience. Gapless playback, 10-band EQ, loudness normalization, live audio visualizations, offline downloads, synced lyrics, Command Palette, Hint Mode, MPRIS2 media controls, and Brand Account switching all belong together in one cohesive tool.
3. **Every byte and every line earns its place:** Keep the dependency tree small, avoid idle background threads, isolate short-lived work (like the idle-exiting QuickJS stream solver), and continuously prune redundant layers instead of letting bloat accumulate across releases.
4. **Local-first & private:** Strict `0600` local session and socket permissions, a loopback-only allowlisted artwork proxy, zero telemetry, and a clean one-command uninstall.

---

## v4.0.0 — Radical Slimming

> ✨ *Now with 50% less memory — and 100% of the music.*

Same exact Swampbox UX — zero features removed, embedded QuickJS (`rquickjs`) retained for bulletproof YouTube Music stream solving — rebuilt under the hood to cut live memory roughly in half, drop 67 crates, and trim over 10% of the codebase.

### Performance & Footprint (v3.4.0 → v4.0.0)

Measured live on Arch / Omarchy via `scripts/bench.sh` (signed in, track loaded, MPRIS2 active):

| Metric | v3.4.0 | **v4.0.0** | Delta |
| :--- | :--- | :--- | :--- |
| **Live Daemon RSS** | `19.22 MB` | **`10.68 MB`** *(15.16 MB streaming)* | **-44.4%** |
| **Live Daemon PSS** | `13.44 MB` | **`6.39 MB`** *(8.96 MB streaming)* | **-52.5%** |
| **PrivateDirty Heap** | `7.30 MB` | **`3.08 MB`** *(4.75 MB streaming)* | **-57.8%** |
| **Daemon Threads** | `7` | **`4`** *(5 streaming)* | **-3 threads** |
| **Open File Descriptors** | `36` | **`17`** | **-52.8%** |
| **Release Binary (stripped, fat LTO)** | `6.53 MB` | **`4.77 MB`** | **-27.0% (-1.76 MB)** |
| **Cargo Packages (`Cargo.lock`)** | `237` | **`170`** | **-67 crates (-28.3%)** |
| **QML / JS LOC** | `10,194` | **`8,957`** | **-1,237 LOC (-12.1%)** |
| **Total First-Party LOC** | `23,509` | **`21,058`** *(11,572 Rust + 529 C + 8,957 QML/JS; 20,064 excl. tests)* | **-2,451 LOC (-10.4%)** |

### What Changed Under the Hood
- **Single shared HTTP/TLS client + `current_thread` Tokio (2-thread blocking cap):** Deduplicated 3 separate `reqwest::Client` instances (and their duplicate TLS root stores/connection pools) into 1 shared client using `rustls-tls-native-roots` over HTTP/1.1 keep-alive, switched the daemon async runtime from `rt-multi-thread` to `current_thread`, and capped the blocking pool to 2 short-lived threads (audio decoding and PipeWire RT remain on their dedicated OS threads).
- **Zero-thread `sd-bus` (`libsystemd.so.0`) MPRIS2 shim:** Replaced `zbus` (-28 crates, -0.74 MB binary) with a compact C vtable shim (`crates/swampbox-daemon/src/mpris_shim.c`) driven directly via Tokio `AsyncFd` on the daemon's single async thread.
- **Dropped `clap`, `tracing`, `tracing-subscriber`, `thiserror`, `hex`, `sha1`, and `sha2`:** Replaced heavy CLI, logging, error proc-macro, and crypto-trait crates (-39 more crates, -0.65 MB binary) with a zero-dependency CLI parser, lightweight `RUST_LOG`-aware `log` stderr logger, standard `Display`/`Error` impls, and an RFC 3174 `sha1_hex` helper in `swampbox-core`.
- **Synchronous CLI hotkeys:** Hotkey subcommands (`play-pause`, `next`, `prev`, `volume`, `status`, etc.) now communicate directly over a synchronous `UnixStream` without booting a Tokio runtime on every keypress.
- **Rust core, engine, player & YTM hardening:** Eliminated middleman `Command`/`RpcResponse`/`BroadcastMsg` enums; collapsed 6 engine `RwLock`s into a single `EngineState` lock; unified ring buffers into const-generic `SpscRing<N>` and decoded Opus directly into `pending_pcm` (-46 KB/track); replaced `parse.rs` `dig()` with `Value::pointer()` and short-circuited `first()`; fixed edge-case bugs in MPRIS seek/volume persistence, queue shuffle/move indexing, singleflight art-cache locking (`watch::channel`), CDP pipe FD leaks (`OwnedFd`), and offline `.part` file cleanup.
- **QML & JS deduplication (-1,237 LOC):** Switched `RowList.qml` delegates to a single `Loader` across 4 `Component`s (~4× fewer live list objects); lifted `CommandPalette`, `HintOverlay`, `ToastPill`, modal focus trapping, and overlay key dispatch into `GlassPopup.qml`; extracted shared `TextField.qml`; merged `LoadingRing` into `ProgressRing.qml`; simplified `RoundedArt.qml`, `AudioVisualizer.qml`, `CoverFlow.qml`, `Service.qml`, `SettingsView.qml`, `LibraryView.qml`, and `HistoryView.qml`.
- **Verification & benchmarking:** Hardened `scripts/check.sh` with a `qmllint` missing-property guard and added `scripts/bench.sh` for repeatable live RAM, binary size, crate count, and LOC tracking.
