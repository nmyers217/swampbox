# Changelog

## Philosophy

A few things Swampbox tries to stick to:

1. **Native over wrapped.** A music player sits in the background all day. It should feel like part of your desktop, not spin up a whole hidden copy of Chromium and eat 500 MB of RAM just to play an audio stream and draw a play button.
2. **Don't strip out the good stuff.** Being lightweight shouldn't mean settling for a terminal-only player from 1998. Gapless playback, 10-band EQ, loudness normalization, a live visualizer, offline downloads, synced lyrics, Command Palette, Hint Mode, MPRIS2 controls, and Brand Account switching all belong in the same app.
3. **Zero bloat, zero excuses.** Don't hide behind shared-library sprawl, idle thread pools, or flattering synthetic benchmarks. Measure the actual `btop` number while music is playing, evict short-lived JS work the second it's done, and delete every layer that doesn't earn its RAM.
4. **Local-first and private.** Strict `0600` local session and socket permissions, a loopback-only allowlisted artwork proxy, zero telemetry, and a clean one-command uninstall.

## v4.0.1: TLS 1.3 PSA Key-Slot Exhaustion Hotfix

- **Fixed playlist playback & artwork failures after concurrent HTTPS bursts (`-0x7f00`, `-0x6e00`, `-0x2700`):** Raised `MBEDTLS_PSA_KEY_SLOT_COUNT` from mbedTLS's default `32` to `256` (`c/vendor/mbedtls_config/sb_mbedtls_config.h`). Each live TLS 1.3 connection holds 4 PSA key slots (plus transient handshake/X.509 slots), so opening a playlist with concurrent artwork fetches alongside pooled keep-alive and audio connections could saturate all 32 slots and trigger mbedTLS 3.6.3's transform-allocation slot leak over long daemon uptime.
- **Zero footprint regression:** Static `musl` binary stays at `1.26 MB` (`0` shared libraries) and `~1.5 MiB` live `btop` RSS.
- **Regression test:** Added `test_tls_psa_slot_capacity` in `c/tests/test_phase2.c` verifying ≥256 PSA key slots are available.

## v4.0.0: The Zero-Dependency Static C11 Rewrite

> 🚀 **Under 2 MB of RAM in `btop` — _while actively playing music_. Zero shared libraries (not even `libc`). Zero crates. One 1.25 MB static Linux binary. 100% of the music.**

We looked at Swampbox v3.4.0 — already 25x lighter than a browser tab at `19.22 MB` — and asked an unreasonable question: *what happens if we stop being polite about dependencies and see how close to the metal a full-featured YouTube Music client can actually get?*

Turns out, pretty absurdly close.

Google's own YouTube Music web app needs a full Chromium engine and half a gig of RAM just to stream audio and draw a play button. Swampbox v4.0 throws out the entire Rust/Tokio/glibc/PipeWire-client stack and rebuilds the daemon from scratch in **pure C11 compiled statically against `musl`** — doing all of it (plus EQ, crossfade, offline downloads, and a live visualizer) in a **1.25 MB** static Linux binary with **literally zero dynamic `.so` dependencies** (`ldd` just shrugs and says `not a dynamic executable` — no `libc`, no `libpipewire`, no `libopus`, no `libdbus`, no `libsystemd`, no `libssl`). It sits at **~1.5 MiB idle** and **~1.5–2.2 MiB in `btop` while actively streaming, decoding, equalizing, and visualizing audio**.

That is **over 90% less memory than v3.4.0** — and roughly **300x lighter than an Electron app or Chrome tab** — while using less RAM than a single high-res album cover PNG in a web browser. And we didn't cut a single feature to get there. Gapless playback, equal-power crossfade, 10-band EQ, loudness normalization, silence trimming, 30 Hz live visualizer, offline downloads, synced lyrics, MPRIS2, Brand Accounts, Command Palette, Hint Mode, and embedded QuickJS YouTube stream solving are all still right here.

### The Numbers (v3.4.0 → v4.0.0)

No PSS gymnastics, no "look how small it is when signed out and doing nothing" tricks — measured live on Arch / Omarchy via `scripts/bench.sh` using the exact `/proc/<pid>/statm` RSS number `btop` prints on your screen (signed in, MPRIS2 active):

| Metric | Google's Web App / Electron | Swampbox v3.4.0 | **Swampbox v4.0.0** | Delta vs v3.4.0 |
| :--- | :--- | :--- | :--- | :--- |
| **Live `btop` RSS (signed-in idle)** | ~500–730 MB | `19.22 MB` | **`~1.55 MiB`** *(0.84 MiB dirty)* | **-91.9%** |
| **Live `btop` RSS (actively playing)** | ~500–730 MB | `19.22 MB` *(idle)* | **`~1.5–2.2 MiB`** *(0.70–1.43 MiB dirty)* | **~-90%** *(while playing)* |
| **Release Binary (stripped)** | ~150+ MB | `6.53 MB` | **`1.25 MB`** *(static `musl`)* | **-80.9% (-5.28 MB)** |
| **Shared Libraries (`ldd` / mapped `.so`)** | 100+ | `7+` *(19+ playing)* | **`0`** *(idle AND playing)* | **Zero `.so` files** |
| **External Crates / Runtime Deps** | Chrome / Electron / $2T of JS | `237` Cargo crates | **`0`** | **-100%** |
| **Daemon Threads / FDs** | 30+ / 200+ | `7` / `36` | **`1` idle · `3` playing** / **`15` FDs** | **-57% threads / -58% FDs** |
| **Clean / Incremental Build** | go make coffee | ~30s / ~4s | **`0.76s`** / **`0.097s`** | **Faster than blinking** |
| **QML / JS LOC** | — | `10,194` | **`9,265`** | **-929 LOC (-9.1%)** |

### The Slightly Unhinged Engineering Under the Hood

- **We evicted `glibc` and every single `.so` on the system (`0` dynamic libraries, ever):** Dynamic `glibc` (`libc.so.6` + `libm.so.6` + `ld.so`) quietly burns ~3.0 MiB of RSS before `main()` even wakes up, and `dlopen`ing `libpipewire` sneaks 14 friends (`libspa-*`, `libdbus`, `libsystemd`, and friends — another ~3.5 MiB) through the side door the second you press Play. Linking statically against `musl` and speaking raw Unix socket protocols wiped **every last `.so` out of `/proc/<pid>/maps`** — idle and playing.
- **Direct `pipewire-pulse` native socket audio:** Instead of paying the 15-library `libpipewire` tax just to hand PCM samples to the audio server, Swampbox opens `$XDG_RUNTIME_DIR/pulse/native` and speaks the native PipeWire/PulseAudio socket protocol directly. You still get real-time 48 kHz streaming, Catmull-Rom resampling across 44.1/48 kHz tracks, a lock-free SPSC ring buffer, 10-band biquad EQ, `-14 LUFS` loudness normalization, equal-power crossfade, silence trimming, a 30 Hz PCM visualizer tap, and automatic stream release after 5 minutes idle.
- **Built-in static Opus + our own pure-C11 MIT AAC-LC decoder (`glint_aac`):** Ships a trimmed decoder-only `libopus 1.5.2` (BSD-3) alongside our pure-C11 MIT port of `glint` AAC-LC — because existing C AAC decoders were either GPL, LGPL, non-OSI, or a 1.2 MB enterprise monolith. Ours is **15.3 KB** of `.text`, scores **81.8 dB SNR** against `libfdk-aac`, and decoded 17,639 real YouTube `.m4a` frames with zero errors. Zero `dlopen`, clean MIT/BSD licensing, and every YouTube Music Opus and 256 kbps AAC-LC stream works out of the box.
- **Quarantined QuickJS `yt-dlp/ejs` subprocess (`0 MB` JS heap in the daemon):** YouTube's obfuscated stream solver (`base.js` + `yt-dlp/ejs`) is a 3.8 MB pile of JavaScript that used to shred the daemon's heap allocator every time you skipped a song. Now it runs inside an ephemeral `swampbox __ejs-worker` subprocess backed by disk-cached QuickJS bytecode (`solver-*.qbc`) that solves your URL, hands it back, and politely self-destructs after 10 seconds idle. QuickJS's VM and heap never even touch the daemon's address space, keeping `btop` RSS rock-steady across hours of listening.
- **Hand-rolled raw-socket plumbing everywhere:** Custom direct UDP DNS resolver (so glibc `libnss_*` can't crash the party), static minimal `mbedTLS 3.6.3` with TLS 1.3 RSA-PSS and `MSG_PEEK` keep-alive pool liveness + idle CA-chain trimming, tiny `tinfl` gzip inflation (`6.5 KB`), in-tree WebM/MP4/DASH demuxer, direct D-Bus Unix socket wire protocol for MPRIS2 (zero `libsystemd`/`libdbus`), direct Hyprland `socket2` listener, loopback keep-alive LRU artwork proxy, and a single `epoll` event loop.
- **Sub-second builds, fuzzing & zero-suppression sanitizers:** Compiles cleanly with `-Wall -Wextra -Werror -Wpedantic` in **`0.097s` incremental** / **`0.76s` clean** (with vendored libs cached). Seven C11 test suites — including 7 golden InnerTube fixtures, 8,000+ fuzz cases (`glint_aac`, WebM/MP4 demuxers, JSON), hostile HTTP failure/cancel tests, 1M-sample lock-free SPSC ring soak, end-to-end mid-crossfade seek/skip + 25-seek rapid burst + live `pipewire-pulse` disconnect/reconnect tests, and a full mocked-InnerTube E2E suite — run under **both** host ASan + UBSan + LSan with **zero leak suppressions** and compiled as static `musl` binaries (`make test-rel`).

### Responsiveness, Visual Polish & UX Improvements

- **4x faster cold Library/Settings open (`1,219 ms → 307 ms` on Wayland, `~15 ms` warm):** Lazy-loaded `Glyph` (`IconImage`), `PanelToolTip`, and `LibraryPanel` tabs so hidden buttons stop burning startup time on theme-icon lookups.
- **Crisper frosted-glass transparency & reliable Hyprland blur:** Rebalanced `ColorBloomBackdrop` base, bloom, and scrim alpha so desktop blur actually shines through behind album art instead of looking like tinted concrete, lowered `swampbox-glass` `ignore_alpha` to `0.3` (matching Omarchy's glassy bar), added automatic blur-rule refresh on `hypr.reloaded`, and fixed a `GlassBlur` teardown guard so shell restarts stop sabotaging compositor blur on their way out the door.
- **Faster first Play after restart & warm API calls (`12–19 ms`):** Persisted EJS player metadata (`latest.json`, 6h TTL) and QuickJS bytecode (`solver-*.qbc`) on disk to skip cold HTML/JS parsing after daemon restart, prewarmed the restored track on startup, added HTTP/1.1 keep-alive to the loopback art proxy, and debounced art-cache LRU sweeps.
- **Flicker-free Command Palette & cleaner QML:** Replaced per-row `MouseArea` handlers with a single persistent `HoverHandler` + `TapHandler`, blocked hover bleed-through across the scrim, lifted `CommandPalette`/`HintOverlay`/`ToastPill` into `GlassPopup.qml`, extracted `TextField.qml`, and consolidated CLI IPC into `Service.qml`.
- **Snappy rapid seeking & reliable startup resume:** Coalesced rapid seek bursts end-to-end across `Service.qml` and `player.c` with `seek_epoch` stale-event filtering and zero-alloc `OPUS_RESET_STATE` so scrubbing never jumps backward, added transparent `pipewire-pulse` disconnect auto-reconnect and `application.process.id` stream tagging (so live PipeWire sink switching works cleanly), restored `"Keep paused on startup"` (`startPaused`) + persisted playing-state auto-resume, and renamed the EQ compressor toggle to `"Dynamic range compressor"` so it's distinct from per-track loudness normalization.
- **Expanded automated test suite & strict lint (`scripts/check.sh` & `scripts/bench.sh --soak`):** 7 C11 suites on both glibc ASan/UBSan/LSan and static `musl`, 21 Node tests (model + prebuilt launcher/uninstall/upgrade), strict `qmllint --missing-property error` across all QML files, `omarchy plugin validate`, offscreen `scripts/qml_smoke.sh` across all 18 QML views/components, `omarchy agent look plugin`, and a repeatable `./scripts/bench.sh --soak` memory/FD/zombie monitor.
