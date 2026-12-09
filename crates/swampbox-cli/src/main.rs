use std::process::{ExitCode, Stdio};

use clap::{Parser, Subcommand};
use serde_json::{Value, json};
use swampbox_core::PLUGIN_ID;
use swampbox_core::config::{DaemonTuning, Paths};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::UnixStream;
use tokio::process::Command;
use tracing_subscriber::EnvFilter;

#[derive(Debug, Parser)]
#[command(
    name = "swampbox",
    version,
    about = "Swampbox YouTube Music daemon and CLI for Omarchy"
)]
struct Cli {
    #[command(subcommand)]
    command: Sub,
}

#[derive(Debug, Subcommand)]
enum Sub {
    /// Run the native Rust YouTube Music audio daemon and Unix-socket RPC bridge.
    Daemon,
    /// Toggle the Swampbox panel in omarchy-shell.
    Toggle,
    /// Open the Swampbox panel in omarchy-shell.
    Open,
    /// Close the Swampbox panel in omarchy-shell.
    Close,
    /// Toggle play/pause.
    PlayPause,
    /// Skip to next track.
    Next,
    /// Go to previous track.
    Prev,
    /// Toggle like on the current track.
    Like,
    /// Get or adjust volume (e.g. `40`, `+5`, `-5`).
    Volume {
        /// Absolute percent (0-100) or relative delta (+N / -N).
        level: String,
    },
    /// Print a concise one-line status summary.
    Status,
    /// Stop the engine and shut down the daemon.
    Quit,
    /// Send any raw JSON-RPC op to the running daemon.
    Call {
        op: String,
        #[arg(default_value = "{}")]
        args: String,
    },
    /// Stream push events from the running daemon until Ctrl+C.
    Events,
    /// Move the Swampbox PipeWire audio stream to a sink.
    AudioMove { sink: String },
    /// Manage the offline audio cache (status, pin-liked, pin-current, play, clear).
    Offline {
        #[command(subcommand)]
        action: OfflineSub,
    },
    /// Stop the daemon and remove all local data, caches, and runtime files.
    Uninstall,
}

#[derive(Debug, Subcommand)]
enum OfflineSub {
    /// Show offline cache status and pinned collections.
    Status,
    /// Pin the currently playing track for offline playback.
    PinCurrent,
    /// Pin all Liked Songs for offline playback.
    PinLiked,
    /// Play cached offline tracks without network access.
    Play {
        /// Optional pinned collection ID (e.g. `liked` or playlist browse ID).
        #[arg(long)]
        collection: Option<String>,
        /// Shuffle the offline queue.
        #[arg(long)]
        shuffle: bool,
    },
    /// Remove all cached offline tracks and pins.
    Clear,
}

#[cfg(target_env = "gnu")]
#[allow(unsafe_code)]
fn configure_allocator() {
    // Cap glibc per-thread malloc arenas and lower mmap/trim thresholds BEFORE
    // Tokio spawns worker threads so transient QuickJS/HTTP allocations return
    // directly to the OS instead of fragmenting 10+ 64 MB thread arenas.
    const M_TRIM_THRESHOLD: std::ffi::c_int = -1;
    const M_MMAP_THRESHOLD: std::ffi::c_int = -3;
    const M_ARENA_MAX: std::ffi::c_int = -8;
    unsafe extern "C" {
        fn mallopt(param: std::ffi::c_int, value: std::ffi::c_int) -> std::ffi::c_int;
    }
    unsafe {
        let _ = mallopt(M_ARENA_MAX, 2);
        let _ = mallopt(M_MMAP_THRESHOLD, 131_072);
        let _ = mallopt(M_TRIM_THRESHOLD, 131_072);
    }
}

fn main() -> ExitCode {
    #[cfg(target_env = "gnu")]
    configure_allocator();

    let filter = EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("info"));
    tracing_subscriber::fmt()
        .with_env_filter(filter)
        .with_writer(std::io::stderr)
        .compact()
        .init();

    let cli = Cli::parse();
    let paths = Paths::from_env();

    let rt = match tokio::runtime::Builder::new_multi_thread()
        .worker_threads(2)
        .enable_all()
        .build()
    {
        Ok(rt) => rt,
        Err(e) => {
            eprintln!("swampbox: failed to start runtime: {e}");
            return ExitCode::FAILURE;
        }
    };

    match rt.block_on(run(cli.command, paths)) {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("swampbox: {msg}");
            ExitCode::FAILURE
        }
    }
}

async fn run(cmd: Sub, paths: Paths) -> Result<(), String> {
    match cmd {
        Sub::Daemon => swampbox_daemon::run_daemon(paths, DaemonTuning::from_env())
            .await
            .map_err(|e| e.to_string()),
        Sub::Toggle => shell_ipc("toggle").await,
        Sub::Open => shell_ipc("open").await,
        Sub::Close => shell_ipc("close").await,
        Sub::PlayPause => rpc_call(&paths, "transport", json!({ "action": "toggle" }))
            .await
            .map(|_| ()),
        Sub::Next => rpc_call(&paths, "transport", json!({ "action": "next" }))
            .await
            .map(|_| ()),
        Sub::Prev => rpc_call(&paths, "transport", json!({ "action": "previous" }))
            .await
            .map(|_| ()),
        Sub::Like => {
            let hello = rpc_call(&paths, "hello", json!({})).await?;
            let vid = hello
                .pointer("/data/player/videoId")
                .and_then(Value::as_str)
                .unwrap_or("");
            if vid.is_empty() {
                return Err("no track loaded".into());
            }
            let cur = hello
                .pointer("/data/player/like")
                .or_else(|| hello.pointer("/data/player/likeStatus"))
                .and_then(Value::as_str)
                .unwrap_or("INDIFFERENT");
            let next = if cur == "LIKE" { "INDIFFERENT" } else { "LIKE" };
            rpc_call(&paths, "like", json!({ "videoId": vid, "status": next }))
                .await
                .map(|_| ())
        }
        Sub::Volume { level } => {
            let target: i64 = if let Some(d) = level.strip_prefix('+') {
                current_volume(&paths).await?
                    + d.parse::<i64>().map_err(|_| "invalid volume delta")?
            } else if let Some(d) = level.strip_prefix('-') {
                current_volume(&paths).await?
                    - d.parse::<i64>().map_err(|_| "invalid volume delta")?
            } else {
                level.parse().map_err(|_| "invalid volume percent")?
            };
            rpc_call(&paths, "volume", json!({ "level": target.clamp(0, 100) }))
                .await
                .map(|_| ())
        }
        Sub::Status => {
            let resp = rpc_call(&paths, "hello", json!({})).await?;
            let eng = resp
                .pointer("/data/engine/status")
                .and_then(Value::as_str)
                .unwrap_or("unknown");
            let signed_in = resp
                .pointer("/data/account/signedIn")
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let acct = if signed_in { "signed in" } else { "signed out" };
            let pstate = resp
                .pointer("/data/player/state")
                .and_then(Value::as_str)
                .unwrap_or("idle");
            let title = resp
                .pointer("/data/player/title")
                .and_then(Value::as_str)
                .unwrap_or("");
            let artist = resp
                .pointer("/data/player/artist")
                .and_then(Value::as_str)
                .unwrap_or("");
            if title.is_empty() {
                println!("engine {eng} · {acct} · {pstate}");
            } else {
                println!("engine {eng} · {acct} · {pstate}: {title} — {artist}");
            }
            Ok(())
        }
        Sub::Quit => rpc_call(&paths, "bridge.quit", json!({})).await.map(|_| ()),
        Sub::Call { op, args } => {
            let parsed: Value =
                serde_json::from_str(&args).map_err(|e| format!("invalid JSON args: {e}"))?;
            print_json(&rpc_call(&paths, &op, parsed).await?)
        }
        Sub::Events => stream_events(&paths).await,
        Sub::AudioMove { sink } => {
            print_json(&rpc_call(&paths, "audio.move", json!({ "sink": sink })).await?)
        }
        Sub::Offline { action } => match action {
            OfflineSub::Status => print_json(&rpc_call(&paths, "offline.status", json!({})).await?),
            OfflineSub::PinCurrent => {
                let hello = rpc_call(&paths, "hello", json!({})).await?;
                let vid = hello
                    .pointer("/data/player/videoId")
                    .and_then(Value::as_str)
                    .unwrap_or("");
                if vid.is_empty() {
                    return Err("no track loaded".into());
                }
                print_json(&rpc_call(&paths, "offline.pin", json!({ "videoId": vid })).await?)
            }
            OfflineSub::PinLiked => print_json(
                &rpc_call(
                    &paths,
                    "offline.pin",
                    json!({ "collectionId": "liked", "kind": "liked", "title": "Liked Songs" }),
                )
                .await?,
            ),
            OfflineSub::Play {
                collection,
                shuffle,
            } => {
                let mut args = serde_json::Map::new();
                if let Some(c) = collection {
                    args.insert("collectionId".into(), Value::String(c));
                }
                if shuffle {
                    args.insert("shuffle".into(), Value::Bool(true));
                }
                print_json(&rpc_call(&paths, "offline.play", Value::Object(args)).await?)
            }
            OfflineSub::Clear => print_json(&rpc_call(&paths, "offline.clear", json!({})).await?),
        },
        Sub::Uninstall => run_uninstall(&paths).await,
    }
}

fn print_json(val: &Value) -> Result<(), String> {
    let pretty = serde_json::to_string_pretty(val).map_err(|e| e.to_string())?;
    println!("{pretty}");
    Ok(())
}

async fn run_uninstall(paths: &Paths) -> Result<(), String> {
    let _ = rpc_call(paths, "bridge.quit", json!({})).await;
    for action in ["stop", "reset-failed"] {
        let _ = Command::new("systemctl")
            .args(["--user", action, "ogremagi-swampbox-engine"])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status()
            .await;
    }

    for dir in [&paths.data_dir, &paths.cache_dir, &paths.runtime_dir] {
        if dir.exists() {
            match std::fs::remove_dir_all(dir) {
                Ok(()) => println!("removed {}", dir.display()),
                Err(e) => eprintln!("warning: could not remove {}: {e}", dir.display()),
            }
        }
    }

    println!(
        "\nSwampbox daemon stopped and local data/caches removed.\n\
         To finish removing the Omarchy plugin, run:\n  \
         omarchy plugin remove {PLUGIN_ID}\n  \
         omarchy restart shell"
    );
    Ok(())
}

async fn current_volume(paths: &Paths) -> Result<i64, String> {
    let resp = rpc_call(paths, "hello", json!({})).await?;
    Ok(resp
        .pointer("/data/player/volume")
        .and_then(Value::as_i64)
        .unwrap_or(50))
}

async fn rpc_call(paths: &Paths, op: &str, args: Value) -> Result<Value, String> {
    let mut stream = UnixStream::connect(&paths.socket_path)
        .await
        .map_err(|e| format!("cannot connect to {}: {e}", paths.socket_path.display()))?;

    let req = json!({ "id": 1, "op": op, "args": args });
    let mut line = serde_json::to_string(&req).map_err(|e| e.to_string())?;
    line.push('\n');
    stream
        .write_all(line.as_bytes())
        .await
        .map_err(|e| e.to_string())?;
    stream.flush().await.map_err(|e| e.to_string())?;

    let mut reader = BufReader::new(stream).lines();
    while let Ok(Some(resp_line)) = reader.next_line().await {
        let val: Value = serde_json::from_str(&resp_line).map_err(|e| e.to_string())?;
        if val.get("id").and_then(Value::as_u64) == Some(1) {
            return Ok(val);
        }
    }
    Err("daemon closed socket before replying".into())
}

async fn stream_events(paths: &Paths) -> Result<(), String> {
    let stream = UnixStream::connect(&paths.socket_path)
        .await
        .map_err(|e| format!("cannot connect to {}: {e}", paths.socket_path.display()))?;
    let mut lines = BufReader::new(stream).lines();
    while let Ok(Some(line)) = lines.next_line().await {
        println!("{line}");
    }
    Ok(())
}

async fn shell_ipc(action: &str) -> Result<(), String> {
    let status = Command::new("/usr/share/omarchy/bin/omarchy-shell")
        .args([PLUGIN_ID, action])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::piped())
        .status()
        .await
        .map_err(|e| format!("omarchy-shell failed: {e}"))?;

    if status.success() {
        Ok(())
    } else {
        Err(format!("omarchy-shell exited with {status}"))
    }
}
