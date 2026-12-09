# Changelog

## v4.0.0 — Radical Slimming

Same exact Swampbox UX — zero features removed, embedded QuickJS (`rquickjs`) retained for bulletproof YouTube Music stream solving — rebuilt under the hood to cut live memory by more than half and strip out 56 crates.

### Performance & Footprint (v3.4.0 → v4.0.0)

Measured live on Arch / Omarchy via `scripts/bench.sh` (signed in, track loaded, MPRIS2 active):

| Metric | v3.4.0 | **v4.0.0** | Delta |
| :--- | :--- | :--- | :--- |
| **Live Daemon RSS** | `19.22 MB` | **`10.58 MB`** | **-45.0%** |
| **Live Daemon PSS** | `13.44 MB` | **`6.28 MB`** | **-53.3%** |
| **PrivateDirty Heap** | `7.30 MB` | **`2.75 MB`** | **-62.3%** |
| **Daemon Threads** | `7` | **`5`** | **-2 threads** |
| **Open File Descriptors** | `36` | **`17`** | **-52.8%** |
| **Release Binary (stripped, fat LTO)** | `6.53 MB` | **`4.86 MB`** | **-25.6% (-1.67 MB)** |
| **Cargo Packages (`Cargo.lock`)** | `237` | **`181`** | **-56 crates (-23.6%)** |
| **QML / JS LOC** | `10,194` | **`9,670`** | **-524 LOC** |

### What Changed Under the Hood
- **Single shared HTTP/TLS client + `current_thread` Tokio:** Deduplicated 3 separate `reqwest::Client` instances (and their duplicate TLS root stores/connection pools) into 1 shared client using `rustls-tls-native-roots` over HTTP/1.1 keep-alive, and switched the daemon async runtime from `rt-multi-thread` to `current_thread` (audio decoding and PipeWire RT remain on their dedicated OS threads).
- **Zero-thread `sd-bus` (`libsystemd.so.0`) MPRIS2 shim:** Replaced `zbus` (-28 crates, -0.74 MB binary) with a tiny C vtable shim (`crates/swampbox-daemon/src/mpris_shim.c`) driven directly via Tokio `AsyncFd` on the daemon's single async thread.
- **Dropped `clap`, `tracing-subscriber`, `thiserror`, and `hex`:** Replaced heavy CLI/regex-filter/proc-macro crates (-28 more crates, -0.61 MB binary) with a zero-dependency CLI parser, lightweight `RUST_LOG`-aware stderr logger, and standard `Display`/`Error` impls.
- **Parser & QML slimming:** Short-circuited InnerTube JSON `first()` traversal (avoiding full-tree `Vec` allocations), compacted `crates/swampbox-core/src/protocol.rs`, compacted `ui/CommandPalette.qml`, and eliminated redundant row-action signal relays across `views/`.
- **Benchmarking:** Added `scripts/bench.sh` for repeatable live RAM, binary size, crate count, and LOC tracking.
