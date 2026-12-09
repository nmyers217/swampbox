use std::fmt;
use std::process::{ExitCode, Stdio};

use serde_json::{Value, json};
use swampbox_core::config::{DaemonTuning, Paths};
use swampbox_core::{PLUGIN_ID, VERSION};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::UnixStream;
use tokio::process::Command;
use tracing::field::{Field, Visit};
use tracing::{Event, Level, Metadata, Subscriber};

#[derive(Debug)]
enum Sub {
    Daemon,
    Toggle,
    Open,
    Close,
    PlayPause,
    Next,
    Prev,
    Like,
    Volume { level: String },
    Status,
    Quit,
    Call { op: String, args: String },
    Events,
    AudioMove { sink: String },
    Offline { action: OfflineSub },
    Uninstall,
}

#[derive(Debug)]
enum OfflineSub {
    Status,
    PinCurrent,
    PinLiked,
    Play {
        collection: Option<String>,
        shuffle: bool,
    },
    Clear,
}

const USAGE: &str = "\
Swampbox YouTube Music daemon and CLI for Omarchy

Usage: swampbox <COMMAND>

Commands:
  daemon         Run the native Rust daemon and Unix-socket RPC bridge
  toggle         Toggle the Swampbox panel in omarchy-shell
  open           Open the Swampbox panel
  close          Close the Swampbox panel
  play-pause     Toggle play/pause
  next           Skip to next track
  prev           Go to previous track
  like           Toggle like on the current track
  volume <LVL>   Set or adjust volume (e.g. 40, +5, -5)
  status         Print a concise one-line status summary
  quit           Stop the engine and shut down the daemon
  call <OP> [JSON]  Send any raw JSON-RPC op to the daemon
  events         Stream push events until Ctrl+C
  audio-move <SINK>  Move PipeWire stream to a sink
  offline <CMD>  Manage offline cache (status|pin-current|pin-liked|play|clear)
  uninstall      Stop daemon and remove all local data/caches
  -V, --version  Print version
  -h, --help     Print help";

enum ParseOutcome {
    Run(Sub),
    PrintAndExit(String),
}

fn parse_args() -> Result<ParseOutcome, String> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let Some(first) = args.first().map(String::as_str) else {
        return Err(USAGE.to_string());
    };
    match first {
        "-V" | "--version" => Ok(ParseOutcome::PrintAndExit(format!("swampbox {VERSION}"))),
        "-h" | "--help" | "help" => Ok(ParseOutcome::PrintAndExit(USAGE.to_string())),
        "daemon" => Ok(ParseOutcome::Run(Sub::Daemon)),
        "toggle" => Ok(ParseOutcome::Run(Sub::Toggle)),
        "open" => Ok(ParseOutcome::Run(Sub::Open)),
        "close" => Ok(ParseOutcome::Run(Sub::Close)),
        "play-pause" => Ok(ParseOutcome::Run(Sub::PlayPause)),
        "next" => Ok(ParseOutcome::Run(Sub::Next)),
        "prev" => Ok(ParseOutcome::Run(Sub::Prev)),
        "like" => Ok(ParseOutcome::Run(Sub::Like)),
        "status" => Ok(ParseOutcome::Run(Sub::Status)),
        "quit" => Ok(ParseOutcome::Run(Sub::Quit)),
        "events" => Ok(ParseOutcome::Run(Sub::Events)),
        "uninstall" => Ok(ParseOutcome::Run(Sub::Uninstall)),
        "volume" => {
            let level = args
                .get(1)
                .cloned()
                .ok_or_else(|| "usage: swampbox volume <0-100|+N|-N>".to_string())?;
            Ok(ParseOutcome::Run(Sub::Volume { level }))
        }
        "audio-move" => {
            let sink = args
                .get(1)
                .cloned()
                .ok_or_else(|| "usage: swampbox audio-move <sink>".to_string())?;
            Ok(ParseOutcome::Run(Sub::AudioMove { sink }))
        }
        "call" => {
            let op = args
                .get(1)
                .cloned()
                .ok_or_else(|| "usage: swampbox call <op> [json]".to_string())?;
            let json_args = args.get(2).cloned().unwrap_or_else(|| "{}".to_string());
            Ok(ParseOutcome::Run(Sub::Call {
                op,
                args: json_args,
            }))
        }
        "offline" => parse_offline_args(&args[1..]),
        other => Err(format!("unknown command: {other}\n\n{USAGE}")),
    }
}

fn parse_offline_args(args: &[String]) -> Result<ParseOutcome, String> {
    let sub = args.first().map_or("status", String::as_str);
    let action = match sub {
        "status" => OfflineSub::Status,
        "pin-current" => OfflineSub::PinCurrent,
        "pin-liked" => OfflineSub::PinLiked,
        "clear" => OfflineSub::Clear,
        "play" => {
            let mut collection = None;
            let mut shuffle = false;
            let mut i = 1;
            while i < args.len() {
                match args[i].as_str() {
                    "--shuffle" => shuffle = true,
                    "--collection" => {
                        i += 1;
                        collection = Some(
                            args.get(i)
                                .cloned()
                                .ok_or_else(|| "--collection requires a value".to_string())?,
                        );
                    }
                    other => {
                        if let Some(val) = other.strip_prefix("--collection=") {
                            collection = Some(val.to_string());
                        } else {
                            return Err(format!("unknown offline play option: {other}"));
                        }
                    }
                }
                i += 1;
            }
            OfflineSub::Play {
                collection,
                shuffle,
            }
        }
        other => {
            return Err(format!(
                "unknown offline subcommand: {other} (expected status|pin-current|pin-liked|play|clear)"
            ));
        }
    };
    Ok(ParseOutcome::Run(Sub::Offline { action }))
}

struct StderrLogger {
    max_level: Level,
}

impl StderrLogger {
    fn from_env() -> Self {
        let raw = std::env::var("RUST_LOG").unwrap_or_default();
        let lower = raw.to_ascii_lowercase();
        let max_level = if lower.contains("trace") {
            Level::TRACE
        } else if lower.contains("debug") {
            Level::DEBUG
        } else if lower.contains("warn") {
            Level::WARN
        } else if lower.contains("error") {
            Level::ERROR
        } else {
            Level::INFO
        };
        Self { max_level }
    }
}

struct MsgVisitor(String);

impl Visit for MsgVisitor {
    fn record_debug(&mut self, field: &Field, value: &dyn fmt::Debug) {
        use fmt::Write;
        if field.name() == "message" {
            let _ = write!(self.0, "{value:?}");
        } else {
            if !self.0.is_empty() {
                self.0.push(' ');
            }
            let _ = write!(self.0, "{}={value:?}", field.name());
        }
    }
}

impl Subscriber for StderrLogger {
    fn enabled(&self, metadata: &Metadata<'_>) -> bool {
        *metadata.level() <= self.max_level
    }
    fn new_span(&self, _span: &tracing::span::Attributes<'_>) -> tracing::span::Id {
        tracing::span::Id::from_u64(1)
    }
    fn record(&self, _span: &tracing::span::Id, _values: &tracing::span::Record<'_>) {}
    fn record_follows_from(&self, _span: &tracing::span::Id, _follows: &tracing::span::Id) {}
    fn event(&self, event: &Event<'_>) {
        if !self.enabled(event.metadata()) {
            return;
        }
        let mut vis = MsgVisitor(String::new());
        event.record(&mut vis);
        eprintln!(
            "{} {}: {}",
            event.metadata().level(),
            event.metadata().target(),
            vis.0
        );
    }
    fn enter(&self, _span: &tracing::span::Id) {}
    fn exit(&self, _span: &tracing::span::Id) {}
}

#[cfg(target_env = "gnu")]
#[allow(unsafe_code)]
fn configure_allocator() {
    // Cap glibc per-thread malloc arenas and lower mmap/trim thresholds BEFORE
    // spawning threads so transient QuickJS/HTTP allocations return directly
    // to the OS instead of fragmenting 64 MB thread arenas.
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

    let cmd = match parse_args() {
        Ok(ParseOutcome::PrintAndExit(msg)) => {
            println!("{msg}");
            return ExitCode::SUCCESS;
        }
        Ok(ParseOutcome::Run(c)) => c,
        Err(msg) => {
            eprintln!("swampbox: {msg}");
            return ExitCode::FAILURE;
        }
    };

    let _ = tracing::subscriber::set_global_default(StderrLogger::from_env());
    let paths = Paths::from_env();

    let rt = match tokio::runtime::Builder::new_current_thread()
        .max_blocking_threads(2)
        .thread_keep_alive(std::time::Duration::from_secs(5))
        .enable_all()
        .build()
    {
        Ok(rt) => rt,
        Err(e) => {
            eprintln!("swampbox: failed to start runtime: {e}");
            return ExitCode::FAILURE;
        }
    };

    match rt.block_on(run(cmd, paths)) {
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
    use std::io::Write;
    let pretty = serde_json::to_string_pretty(val).map_err(|e| e.to_string())?;
    let mut out = std::io::stdout().lock();
    if let Err(e) = writeln!(out, "{pretty}")
        && e.kind() != std::io::ErrorKind::BrokenPipe
    {
        return Err(e.to_string());
    }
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
