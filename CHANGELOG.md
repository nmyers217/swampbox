# Changelog

## Philosophy

A few things Swampbox tries to stick to:

1. **Native over wrapped.** A music player sits in the background all day. It should feel like part of your desktop, not eat 500 MB of RAM running a hidden copy of Chromium just to play audio.
2. **Don't strip out the good stuff.** Being lightweight shouldn't mean settling for a bare-bones player. Gapless playback, 10-band EQ, loudness normalization, a live visualizer, offline downloads, synced lyrics, Command Palette, Hint Mode, MPRIS2 controls, and Brand Account switching all belong in the same app.
3. **Zero bloat, zero excuses.** Don't hide behind shared-library sprawl, idle thread pools, or fake benchmarks. Measure the real `btop` number while music is actually playing, isolate short-lived JS work so it leaves zero footprint behind, and cut every layer that doesn't earn its keep.
4. **Local-first and private.** Strict `0600` local session and socket permissions, a loopback-only allowlisted artwork proxy, zero telemetry, and a clean one-command uninstall.

## v4.0.0: The Zero-Dependency Static C11 Rewrite

> 🚀 **Under 2 MB of RAM in `btop` — *while actively playing music*. Zero shared libraries. Zero crates. One 1.25 MB static Linux binary. 100% of the music.**

We looked at Swampbox v3.4.0 — already 25x lighter than a browser tab at `19.22 MB` — and asked a ridiculous question: *how close to the metal can a full-featured YouTube Music client actually get?*

Turns out, way closer than anyone thought possible.

Swampbox v4.0 throws out the entire Rust/Tokio/glibc/PipeWire-client dependency stack and rebuilds the daemon from scratch in **pure C11 compiled statically against `musl`**. The result is genuinely wild: a single **1.25 MB** static binary with **literally zero dynamic `.so` dependencies** (`not a dynamic executable` — not `libc`, not `libpipewire`, not `libopus`, not `libdbus`, not `libsystemd`, not `libssl`) that sits at **~1.5 MiB idle** and **~1.5–2.2 MiB in `btop` while actively streaming, decoding, equalizing, and visualizing audio**.

That is **over 90% less memory than v3.4.0** — and roughly **300x lighter than an Electron app or browser tab** — without cutting a single feature. Gapless playback, equal-power crossfade, 10-band EQ, loudness normalization, silence trimming, 30 Hz live visualizer, offline downloads, synced lyrics, MPRIS2, Brand Accounts, Command Palette, Hint Mode, and embedded QuickJS YouTube stream solving are all still right here.

### The Numbers (v3.4.0 → v4.0.0)

No PSS tricks, no cold signed-out cherry-picking — measured live on Arch / Omarchy via `scripts/bench.sh` using the exact `/proc/<pid>/statm` RSS number `btop` displays (signed in, MPRIS2 active):

| Metric | Browser / Electron | Swampbox v3.4.0 | **Swampbox v4.0.0** | Delta vs v3.4.0 |
| :--- | :--- | :--- | :--- | :--- |
| **Live `btop` RSS (signed-in idle)** | ~500–730 MB | `19.22 MB` | **`~1.55 MiB`** *(0.84 MiB dirty)* | **-91.9%** |
| **Live `btop` RSS (actively playing)** | ~500–730 MB | `19.22 MB` *(idle)* | **`~1.5–2.2 MiB`** *(0.70–1.43 MiB dirty)* | **~-90% *while playing*** |
| **Release Binary (stripped)** | ~150+ MB | `6.53 MB` | **`1.25 MB`** *(static `musl`)* | **-80.9% (-5.28 MB)** |
| **Shared Libraries (`ldd` / mapped `.so`)** | 100+ | `7+` *(19+ playing)* | **`0`** *(idle AND playing)* | **Zero `.so` files** |
| **External Crates / Runtime Deps** | Chromium / Node | `237` Cargo crates | **`0`** | **-100%** |
| **Daemon Threads / FDs** | 30+ / 200+ | `7` / `36` | **`1` idle · `3` playing** / **`15` FDs** | **-57% threads / -58% FDs** |
| **Clean / Incremental Build** | minutes | ~30s / ~4s | **`0.76s`** / **`0.097s`** | **Sub-second rebuilds** |
| **QML / JS LOC** | — | `10,194` | **`9,215`** | **-979 LOC (-9.6%)** |

### The Crazy Stuff Under the Hood

- **True static `musl` binary (`0` dynamic libraries, ever):** Dynamic `glibc` (`libc.so.6` + `libm.so.6` + `ld.so`) alone eats ~3.0 MiB of RSS before `main()` even runs, and `dlopen`ing `libpipewire` drags another ~3.5 MiB of `libspa`/`libdbus`/`libsystemd` shared libraries into RAM on the first track. Linking statically against `musl` and speaking directly to local Unix sockets wiped out **every single `.so` in `/proc/<pid>/maps`** — idle and playing.
- **Direct `pipewire-pulse` native socket audio:** Instead of loading `libpipewire-0.3` and 14 transitive libraries, Swampbox talks the native PipeWire/PulseAudio Unix socket protocol (`$XDG_RUNTIME_DIR/pulse/native`) directly over raw sockets. You still get real-time 48 kHz streaming, Catmull-Rom resampling across 44.1/48 kHz tracks, a lock-free SPSC ring buffer, 10-band biquad EQ, `-14 LUFS` loudness normalization, equal-power crossfade, silence trimming, a 30 Hz PCM visualizer tap, and automatic stream release after 5 minutes idle.
- **Built-in static Opus + our own pure-C11 MIT AAC-LC decoder (`glint_aac`):** Ships a trimmed decoder-only `libopus 1.5.2` (BSD-3) right next to our pure-C11 MIT port of `glint` AAC-LC — just **15.3 KB** of `.text` scoring **81.8 dB SNR** against `libfdk-aac` with zero errors across 17,639 real YouTube `.m4a` frames. Zero `dlopen`, zero GPL/LGPL/non-OSI codecs, and every YouTube Music Opus and 256 kbps AAC-LC stream works straight out of the box.
- **Ephemeral QuickJS `yt-dlp/ejs` subprocess (`0 MB` JS heap in the daemon):** YouTube's obfuscated stream solver (`base.js` + `yt-dlp/ejs`) runs in a self-invoked `swampbox __ejs-worker` subprocess backed by disk-cached QuickJS bytecode (`solver-*.qbc`) that solves the stream URL and auto-exits after 10 seconds idle. QuickJS's VM, `.text` pages, and multi-megabyte JS heap never even enter the daemon's address space, keeping `btop` RSS completely flat across hours of listening.
- **Zero-middleman networking & desktop plumbing:** Custom direct UDP DNS resolver (zero glibc `libnss_*` bloat), static minimal `mbedTLS 3.6.3` with TLS 1.3 RSA-PSS and `MSG_PEEK` keep-alive pool liveness + idle CA-chain trimming, tiny `tinfl` gzip decompression (`6.5 KB`), in-tree WebM/MP4/DASH demuxer, direct D-Bus Unix socket wire protocol for MPRIS2 (zero `libsystemd`/`libdbus`), direct Hyprland `socket2` listener, loopback keep-alive LRU artwork proxy, and a single `epoll` event loop.
- **Sub-second builds & zero-suppression sanitizers:** Compiles cleanly with `-Wall -Wextra -Werror -Wpedantic` in **`0.097s` incremental** / **`0.76s` clean** (with vendored libs cached). Six C11 test suites — including 7 golden InnerTube fixtures, synthetic & real offline decode/seek stress tests, and a full mocked-InnerTube E2E suite — run under ASan + UBSan + LSan with **zero leak suppressions**.

### Responsiveness, Visual Polish & UX Improvements

- **4x faster cold Library/Settings open (`1,219 ms → 307 ms` on Wayland, `~15 ms` warm):** Lazy-loaded `Glyph` (`IconImage`), `PanelToolTip`, and `LibraryPanel` tabs so hidden buttons stop burning startup time on theme-icon lookups.
- **Crisper frosted-glass transparency & reliable Hyprland blur:** Rebalanced `ColorBloomBackdrop` base, bloom, and scrim alpha so desktop blur shines cleanly behind album art, lowered `swampbox-glass` `ignore_alpha` to `0.3` (matching Omarchy's glassy bar), added automatic blur-rule refresh on `hypr.reloaded`, and fixed a `GlassBlur` teardown guard so shell restarts never clobber compositor blur.
- **Faster first Play after restart & warm API calls (`12–19 ms`):** Persisted EJS player metadata (`latest.json`, 6h TTL) and QuickJS bytecode (`solver-*.qbc`) on disk to skip cold HTML/JS parsing after daemon restart, prewarmed the restored track on startup, added HTTP/1.1 keep-alive to the loopback art proxy, and debounced art-cache LRU sweeps.
- **Flicker-free Command Palette & cleaner QML:** Replaced per-row `MouseArea` handlers with a single persistent `HoverHandler` + `TapHandler`, blocked hover bleed-through across the scrim, lifted `CommandPalette`/`HintOverlay`/`ToastPill` into `GlassPopup.qml`, extracted `TextField.qml`, and consolidated CLI IPC into `Service.qml`.
- **Expanded automated test suite (`scripts/check.sh`):** 6 C11 ASan/UBSan/LSan suites, 19 Node tests (model + prebuilt launcher fallback), `qmllint`, `omarchy plugin validate`, offscreen `scripts/qml_smoke.sh` across all 18 QML views/components, and `omarchy agent look plugin`.
