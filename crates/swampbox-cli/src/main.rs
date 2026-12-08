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
    /// Stop the daemon and remove all local data, caches, and runtime files.
    Uninstall,
}

#[tokio::main(flavor = "multi_thread", worker_threads = 2)]
async fn main() -> ExitCode {
    let filter = EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("info"));
    tracing_subscriber::fmt()
        .with_env_filter(filter)
        .with_writer(std::io::stderr)
        .compact()
        .init();

    let cli = Cli::parse();
    let paths = Paths::from_env();

    match run(cli.command, paths).await {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("swampbox: {msg}");
            ExitCode::FAILURE
        }
    }
}

async fn run(cmd: Sub, paths: Paths) -> Result<(), String> {
    match cmd {
        Sub::Daemon => {
            let tuning = DaemonTuning::from_env();
            swampbox_daemon::run_daemon(paths, tuning)
                .await
                .map_err(|e| e.to_string())
        }
        Sub::Toggle => shell_ipc("toggle").await,
        Sub::Open => shell_ipc("open").await,
        Sub::Close => shell_ipc("close").await,
        Sub::PlayPause => {
            let _ = rpc_call(&paths, "transport", json!({ "action": "toggle" })).await?;
            Ok(())
        }
        Sub::Next => {
            let _ = rpc_call(&paths, "transport", json!({ "action": "next" })).await?;
            Ok(())
        }
        Sub::Prev => {
            let _ = rpc_call(&paths, "transport", json!({ "action": "previous" })).await?;
            Ok(())
        }
        Sub::Like => {
            let hello = rpc_call(&paths, "hello", json!({})).await?;
            let player = hello.get("data").and_then(|d| d.get("player"));
            let vid = player
                .and_then(|p| p.get("videoId"))
                .and_then(Value::as_str)
                .unwrap_or("");
            if vid.is_empty() {
                return Err("no track loaded".into());
            }
            let cur = player
                .and_then(|p| p.get("likeStatus"))
                .and_then(Value::as_str)
                .unwrap_or("INDIFFERENT");
            let next = if cur == "LIKE" { "INDIFFERENT" } else { "LIKE" };
            let _ = rpc_call(&paths, "like", json!({ "videoId": vid, "status": next })).await?;
            Ok(())
        }
        Sub::Volume { level } => {
            let target: i64 = if let Some(delta) = level.strip_prefix('+') {
                let d: i64 = delta.parse().map_err(|_| "invalid volume delta")?;
                current_volume(&paths).await? + d
            } else if let Some(delta) = level.strip_prefix('-') {
                let d: i64 = delta.parse().map_err(|_| "invalid volume delta")?;
                current_volume(&paths).await? - d
            } else {
                level.parse().map_err(|_| "invalid volume percent")?
            };
            let clamped = target.clamp(0, 100);
            let _ = rpc_call(&paths, "volume", json!({ "level": clamped })).await?;
            Ok(())
        }
        Sub::Status => {
            let resp = rpc_call(&paths, "hello", json!({})).await?;
            let data = resp.get("data").unwrap_or(&Value::Null);
            let eng_status = data
                .get("engine")
                .and_then(|e| e.get("status"))
                .and_then(Value::as_str)
                .unwrap_or("unknown");
            let signed_in = data
                .get("account")
                .and_then(|a| a.get("signedIn"))
                .and_then(Value::as_bool)
                .unwrap_or(false);
            let acct = if signed_in { "signed in" } else { "signed out" };
            let player = data.get("player");
            let pstate = player
                .and_then(|p| p.get("state"))
                .and_then(Value::as_str)
                .unwrap_or("idle");
            let title = player
                .and_then(|p| p.get("title"))
                .and_then(Value::as_str)
                .unwrap_or("");
            let artist = player
                .and_then(|p| p.get("artist"))
                .and_then(Value::as_str)
                .unwrap_or("");

            if title.is_empty() {
                println!("engine {eng_status} · {acct} · {pstate}");
            } else {
                println!("engine {eng_status} · {acct} · {pstate}: {title} — {artist}");
            }
            Ok(())
        }
        Sub::Quit => {
            let _ = rpc_call(&paths, "bridge.quit", json!({})).await?;
            Ok(())
        }
        Sub::Call { op, args } => {
            let parsed: Value =
                serde_json::from_str(&args).map_err(|e| format!("invalid JSON args: {e}"))?;
            let resp = rpc_call(&paths, &op, parsed).await?;
            let pretty = serde_json::to_string_pretty(&resp).map_err(|e| e.to_string())?;
            println!("{pretty}");
            Ok(())
        }
        Sub::Events => stream_events(&paths).await,
        Sub::AudioMove { sink } => {
            let resp = rpc_call(&paths, "audio.move", json!({ "sink": sink })).await?;
            let pretty = serde_json::to_string_pretty(&resp).map_err(|e| e.to_string())?;
            println!("{pretty}");
            Ok(())
        }
        Sub::Uninstall => run_uninstall(&paths).await,
    }
}

async fn run_uninstall(paths: &Paths) -> Result<(), String> {
    let _ = rpc_call(paths, "bridge.quit", json!({})).await;
    let _ = Command::new("systemctl")
        .args(["--user", "stop", "ogremagi-swampbox-engine"])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .await;
    let _ = Command::new("systemctl")
        .args(["--user", "reset-failed", "ogremagi-swampbox-engine"])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .await;

    for dir in [&paths.data_dir, &paths.cache_dir, &paths.runtime_dir] {
        if dir.exists() {
            if let Err(e) = std::fs::remove_dir_all(dir) {
                eprintln!("warning: could not remove {}: {e}", dir.display());
            } else {
                println!("removed {}", dir.display());
            }
        }
    }

    println!();
    println!("Swampbox daemon stopped and local data/caches removed.");
    println!("To finish removing the Omarchy plugin, run:");
    println!("  omarchy plugin remove {PLUGIN_ID}");
    println!("  omarchy restart shell");
    Ok(())
}

async fn current_volume(paths: &Paths) -> Result<i64, String> {
    let resp = rpc_call(paths, "hello", json!({})).await?;
    Ok(resp
        .get("data")
        .and_then(|d| d.get("player"))
        .and_then(|p| p.get("volume"))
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
