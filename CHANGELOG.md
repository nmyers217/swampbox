# Changelog

## v4.0.0 — Radical Slimming

Same exact Swampbox UX — zero features removed, embedded QuickJS (`rquickjs`) retained for bulletproof YouTube Music stream solving — rebuilt under the hood to cut live memory by more than half and strip out 67 crates.

### Performance & Footprint (v3.4.0 → v4.0.0)

Measured live on Arch / Omarchy via `scripts/bench.sh` (signed in, track loaded, MPRIS2 active):

| Metric | v3.4.0 | **v4.0.0** | Delta |
| :--- | :--- | :--- | :--- |
| **Live Daemon RSS** | `19.22 MB` | **`10.32 MB`** *(15.16 MB streaming)* | **-46.3%** |
| **Live Daemon PSS** | `13.44 MB` | **`6.10 MB`** *(8.96 MB streaming)* | **-54.6%** |
| **PrivateDirty Heap** | `7.30 MB` | **`2.52 MB`** *(4.75 MB streaming)* | **-65.5%** |
| **Daemon Threads** | `7` | **`4`** *(5 streaming)* | **-3 threads** |
| **Open File Descriptors** | `36` | **`17`** | **-52.8%** |
| **Release Binary (stripped, fat LTO)** | `6.53 MB` | **`4.82 MB`** | **-26.2% (-1.71 MB)** |
| **Cargo Packages (`Cargo.lock`)** | `237` | **`170`** | **-67 crates (-28.3%)** |
| **QML / JS LOC** | `10,194` | **`9,535`** | **-659 LOC** |
| **Total First-Party LOC** | `23,509` | **`23,122`** *(13,058 Rust + 529 C + 9,535 QML/JS)* | **-387 LOC** |

### What Changed Under the Hood
- **Single shared HTTP/TLS client + `current_thread` Tokio (2-thread blocking cap):** Deduplicated 3 separate `reqwest::Client` instances (and their duplicate TLS root stores/connection pools) into 1 shared client using `rustls-tls-native-roots` over HTTP/1.1 keep-alive, switched the daemon async runtime from `rt-multi-thread` to `current_thread`, and capped the blocking pool to 2 short-lived threads (audio decoding and PipeWire RT remain on their dedicated OS threads).
- **Zero-thread `sd-bus` (`libsystemd.so.0`) MPRIS2 shim:** Replaced `zbus` (-28 crates, -0.74 MB binary) with a compact C vtable shim (`crates/swampbox-daemon/src/mpris_shim.c`) driven directly via Tokio `AsyncFd` on the daemon's single async thread.
- **Dropped `clap`, `tracing`, `tracing-subscriber`, `thiserror`, `hex`, `sha1`, and `sha2`:** Replaced heavy CLI, logging, error proc-macro, and crypto-trait crates (-39 more crates, -0.65 MB binary) with a zero-dependency CLI parser, lightweight `RUST_LOG`-aware `log` stderr logger, standard `Display`/`Error` impls, and an RFC 3174 `sha1_hex` helper in `swampbox-core`.
- **Structural Rust & QML/JS slimming:** Removed dead legacy ops/types and unused `Model.js` helpers; zero-clone RPC argument parsing in `protocol.rs`; zero-allocation `best_thumb` & `parse_seconds` and short-circuited `first()` traversal in `parse.rs`; deduplicated `player/mod.rs` DSP/prefetch/prefill/error loops, `engine/mod.rs` session/playback helpers, and `offline.rs` snapshot/batch helpers; compacted `ui/CommandPalette.qml`, `Service.qml`, `player/Drawers.qml`, `player/AudioVisualizer.qml`, and `views/SettingsView.qml`; and eliminated redundant row-action signal relays across `views/`.
- **Benchmarking:** Added `scripts/bench.sh` for repeatable live RAM, binary size, crate count, and LOC tracking.
